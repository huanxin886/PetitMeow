package com.aliothmoon.maafw.telemetry

import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.os.BatteryManager
import android.os.Build
import android.os.PowerManager
import com.aliothmoon.maafw.runner.LiveThermalStatusBus
import com.aliothmoon.maafw.util.HttpClientHelper
import com.aliothmoon.maafw.util.await
import okhttp3.HttpUrl.Companion.toHttpUrl
import okhttp3.MediaType
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.RequestBody.Companion.toRequestBody
import timber.log.Timber
import java.util.concurrent.TimeUnit

/** 遥测 HTTP 传输最小响应快照：仅提取状态码与可选 `Retry-After` 头，避免暴露原始响应造成连接泄漏。 */
data class TelemetryHttpResponse(
    val statusCode: Int,
    val retryAfterHeader: String? = null,
)

/**
 * 遥测退避重试策略：
 * - 仅在 HTTP `429` / `503` 时解析 RFC 9110 纯非负十进制整数秒 `Retry-After`；
 * - 严格防 `Long` 与毫秒乘法溢出并钳位到 `1_000L..30_000L`；
 * - 缺省、负值、非纯数字、HTTP-date 或其他状态码一律回退调用方指定的 [fallbackDelayMs]。
 */
object TelemetryRetryPolicy {
    const val MIN_RETRY_AFTER_MS: Long = 1_000L
    const val MAX_RETRY_AFTER_MS: Long = 30_000L
    private const val MAX_RETRY_AFTER_SECONDS: Long = MAX_RETRY_AFTER_MS / 1_000L

    fun resolveRetryDelayMs(
        statusCode: Int,
        retryAfterHeader: String?,
        fallbackDelayMs: Long,
    ): Long {
        val safeFallback = fallbackDelayMs.coerceAtLeast(0L)
        if (statusCode != 429 && statusCode != 503) return safeFallback
        val trimmed = retryAfterHeader?.trim().orEmpty()
        if (trimmed.isEmpty() || !trimmed.all { it in '0'..'9' }) return safeFallback
        // 纯非负 ASCII 十进制数若超出 Long.MAX_VALUE，必定远大于 30 秒上限，直接安全钳位至 30_000L 防止溢出
        val seconds = trimmed.toLongOrNull() ?: return MAX_RETRY_AFTER_MS
        if (seconds >= MAX_RETRY_AFTER_SECONDS) return MAX_RETRY_AFTER_MS
        return (seconds * 1_000L).coerceIn(MIN_RETRY_AFTER_MS, MAX_RETRY_AFTER_MS)
    }
}

/**
 * 遥测短超时 HTTP 客户端派生与原始字节发送辅助：
 * - 基于共享 `OkHttpClient.newBuilder()` 派生，100% 复用连接池、分发器与系统 HTTP 代理配置；
 * - 严禁覆写 proxy 或 proxySelector，确保始终遵守系统代理红线。
 */
object TelemetryHttpClient {
    const val DEFAULT_CONNECT_TIMEOUT_MS: Long = 10_000L
    const val DEFAULT_READ_TIMEOUT_MS: Long = 15_000L
    const val DEFAULT_WRITE_TIMEOUT_MS: Long = 15_000L
    const val DEFAULT_CALL_TIMEOUT_MS: Long = 20_000L

    fun deriveShortTimeoutClient(
        parent: OkHttpClient,
        connectTimeoutMs: Long = DEFAULT_CONNECT_TIMEOUT_MS,
        readTimeoutMs: Long = DEFAULT_READ_TIMEOUT_MS,
        writeTimeoutMs: Long = DEFAULT_WRITE_TIMEOUT_MS,
        callTimeoutMs: Long = DEFAULT_CALL_TIMEOUT_MS,
    ): OkHttpClient = parent.newBuilder()
        .connectTimeout(connectTimeoutMs.coerceAtLeast(1L), TimeUnit.MILLISECONDS)
        .readTimeout(readTimeoutMs.coerceAtLeast(1L), TimeUnit.MILLISECONDS)
        .writeTimeout(writeTimeoutMs.coerceAtLeast(1L), TimeUnit.MILLISECONDS)
        .callTimeout(callTimeoutMs.coerceAtLeast(1L), TimeUnit.MILLISECONDS)
        .build()

    internal suspend fun postBytes(
        client: OkHttpClient,
        url: String,
        bytes: ByteArray,
        mediaType: MediaType,
        headers: Map<String, String> = emptyMap(),
    ): TelemetryHttpResponse {
        val request = Request.Builder()
            .url(url.toHttpUrl())
            .apply {
                headers.forEach { (k, v) ->
                    if (!k.equals(HttpClientHelper.CONTENT_TYPE, ignoreCase = true)) header(k, v)
                }
            }
            .post(bytes.toRequestBody(mediaType))
            .build()
        return client.newCall(request).await().use { response ->
            TelemetryHttpResponse(
                statusCode = response.code,
                retryAfterHeader = response.header("Retry-After"),
            )
        }
    }
}

/** 通道 3 单图优化直传门禁的暂停原因码（纯英文稳定标识）。 */
enum class UploadGatePauseReason(val wireReason: String) {
    OFFLINE("network_offline"),
    CELLULAR_OR_METERED("network_cellular_or_metered"),
    VPN_WITHOUT_UNMETERED_LAN("network_vpn_without_unmetered_wifi_or_ethernet"),
    LOW_BATTERY("battery_low_unplugged"),
    THERMAL_SEVERE("thermal_severe"),
    THERMAL_HIGH_TEMP("thermal_high_temp"),
}

/** 通道 3 单图优化直传门禁决策。 */
data class UploadGateDecision(
    val allowed: Boolean,
    val reason: UploadGatePauseReason? = null,
) {
    companion object {
        val ALLOW: UploadGateDecision = UploadGateDecision(allowed = true, reason = null)

        fun pause(reason: UploadGatePauseReason): UploadGateDecision =
            UploadGateDecision(allowed = false, reason = reason)
    }
}

/**
 * 通道 3（`OptimizeImageUploader`）专属网络、电量与温控直传门禁接口。
 * 严禁接入通道 1（`RunsTelemetryReporter`），避免高温/低电/蜂窝场景下丢失高价值运行中断统计。
 */
fun interface OptimizeUploadGate {
    fun evaluate(): UploadGateDecision

    companion object {
        val ALLOW_ALL: OptimizeUploadGate = OptimizeUploadGate { UploadGateDecision.ALLOW }
    }
}

/** 单条网络能力的只读快照（与 Android `NetworkCapabilities` 1:1 映射，支持纯 JVM 决策单测）。 */
data class NetworkCapabilitiesSnapshot(
    val hasInternet: Boolean = true,
    val isValidated: Boolean = false,
    val isNotMetered: Boolean = false,
    val hasWifi: Boolean = false,
    val hasEthernet: Boolean = false,
    val hasCellular: Boolean = false,
    val hasVpn: Boolean = false,
)

/** 当前活跃网络与全部已知网络的只读快照，用于 VPN-Safe 底层 Wi-Fi/Ethernet 识别。 */
data class ConnectivitySnapshot(
    val active: NetworkCapabilitiesSnapshot? = null,
    val allNetworks: List<NetworkCapabilitiesSnapshot> = emptyList(),
)

/**
 * 电量与温控只读快照：
 * - [batteryPct] 为 `0..100` 或 `null`；
 * - [charging] 为是否正在充电（含 AC/USB/无线/满电）；
 * - [thermalSevere] 在 API 29+ 对应 `PowerManager.currentThermalStatus >= THERMAL_STATUS_SEVERE`，
 *   为 `null` 表示 API 28 或系统未提供热状态；
 * - [liveTempC] 来自 [LiveThermalStatusBus] 实时读数，优先于 [stickyBatteryTempC]。
 */
data class PowerThermalSnapshot(
    val batteryPct: Int? = null,
    val charging: Boolean = false,
    val thermalSevere: Boolean? = null,
    val liveTempC: Float? = null,
    val stickyBatteryTempC: Float? = null,
)

const val DEFAULT_GATE_MIN_BATTERY_PCT: Int = 15
const val DEFAULT_GATE_MAX_BATTERY_TEMP_C: Float = 45.0f

/**
 * 纯 JVM 可测的通道 3 网络（VPN-Safe）+ 低电 + 温控门禁核心判定：
 * 1. 无活跃网络或无互联网能力 → 暂停；
 * 2. 非 VPN 场景：蜂窝或计量网络（含计量热点）→ 暂停，否则放行；
 * 3. VPN 场景：从 `allNetworks` 过滤 `!hasVpn && hasInternet` 作为底层网络集合，优先取已校验子集，
 *    若国内 ROM 因无法访问 `gstatic` 导致底层 Wi-Fi 均未标记 `VALIDATED`，自动回退至全部底层网络，
 *    只要存在 `(hasWifi || hasEthernet) && isNotMetered` 即放行，否则暂停（拦截纯蜂窝+VPN / 计量热点+VPN）；
 * 4. 低电保护：`batteryPct < minBatteryPct && !charging` → 暂停；
 * 5. 温控保护：API 29+ `thermalSevere == true` → 暂停，其余回退检查 `(liveTempC ?: stickyBatteryTempC) >= maxBatteryTempC`。
 */
fun evaluateNetworkAndPowerGate(
    network: ConnectivitySnapshot,
    power: PowerThermalSnapshot,
    minBatteryPct: Int = DEFAULT_GATE_MIN_BATTERY_PCT,
    maxBatteryTempC: Float = DEFAULT_GATE_MAX_BATTERY_TEMP_C,
): UploadGateDecision {
    val active = network.active
    if (active == null || !active.hasInternet) {
        return UploadGateDecision.pause(UploadGatePauseReason.OFFLINE)
    }
    if (!active.hasVpn) {
        if (active.hasCellular || !active.isNotMetered) {
            return UploadGateDecision.pause(UploadGatePauseReason.CELLULAR_OR_METERED)
        }
    } else {
        val underlying = network.allNetworks.filter { !it.hasVpn && it.hasInternet }
        val preferred = underlying.filter { it.isValidated }.ifEmpty { underlying }
        val hasUnmeteredLan = preferred.any { (it.hasWifi || it.hasEthernet) && it.isNotMetered }
        if (!hasUnmeteredLan) {
            return UploadGateDecision.pause(UploadGatePauseReason.VPN_WITHOUT_UNMETERED_LAN)
        }
    }

    if (power.batteryPct != null && power.batteryPct < minBatteryPct && !power.charging) {
        return UploadGateDecision.pause(UploadGatePauseReason.LOW_BATTERY)
    }

    if (power.thermalSevere == true) {
        return UploadGateDecision.pause(UploadGatePauseReason.THERMAL_SEVERE)
    }
    val effectiveTempC = power.liveTempC?.takeIf { it.isFinite() }
        ?: power.stickyBatteryTempC?.takeIf { it.isFinite() }
    if (effectiveTempC != null && effectiveTempC >= maxBatteryTempC) {
        return UploadGateDecision.pause(UploadGatePauseReason.THERMAL_HIGH_TEMP)
    }

    return UploadGateDecision.ALLOW
}

/**
 * Android 端零轮询按需采样的通道 3 网络与电源/温控门禁实现：
 * 仅在每次准备发送优化图前单次读取 `ConnectivityManager`、sticky `ACTION_BATTERY_CHANGED`、
 * `PowerManager`（严格 `SDK_INT >= Q` 保护）与 [LiveThermalStatusBus]，不注册任何后台广播或定时轮询器。
 */
class AndroidNetworkAndPowerGate(
    context: Context,
    private val minBatteryPct: Int = DEFAULT_GATE_MIN_BATTERY_PCT,
    private val maxBatteryTempC: Float = DEFAULT_GATE_MAX_BATTERY_TEMP_C,
    private val liveThermalTempProvider: () -> Float? = { LiveThermalStatusBus.state.value.temperatureCelsius },
) : OptimizeUploadGate {
    private val appContext: Context = context.applicationContext ?: context

    override fun evaluate(): UploadGateDecision = evaluateNetworkAndPowerGate(
        network = readConnectivitySnapshot(),
        power = readPowerThermalSnapshot(),
        minBatteryPct = minBatteryPct,
        maxBatteryTempC = maxBatteryTempC,
    )

    private fun readConnectivitySnapshot(): ConnectivitySnapshot {
        val cm = runCatching {
            appContext.getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager
        }.getOrNull() ?: return ConnectivitySnapshot()
        return runCatching {
            val activeNetwork = cm.activeNetwork
            val activeCaps = activeNetwork?.let { cm.getNetworkCapabilities(it) }?.toSnapshot()
            @Suppress("DEPRECATION")
            val allCaps = cm.allNetworks.mapNotNull { net ->
                cm.getNetworkCapabilities(net)?.toSnapshot()
            }
            ConnectivitySnapshot(active = activeCaps, allNetworks = allCaps)
        }.getOrElse { err ->
            Timber.w(err, "[telemetry] failed to query ConnectivityManager snapshot")
            ConnectivitySnapshot()
        }
    }

    private fun readPowerThermalSnapshot(): PowerThermalSnapshot {
        val sticky = runCatching {
            appContext.registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
        }.getOrNull()
        val batteryPct = sticky?.let { intent ->
            val level = intent.getIntExtra(BatteryManager.EXTRA_LEVEL, -1)
            val scale = intent.getIntExtra(BatteryManager.EXTRA_SCALE, -1)
            if (level >= 0 && scale > 0) {
                ((level * 100L) / scale).toInt().coerceIn(0, 100)
            } else {
                null
            }
        }
        val charging = sticky?.let { intent ->
            val status = intent.getIntExtra(BatteryManager.EXTRA_STATUS, -1)
            val plugged = intent.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0)
            status == BatteryManager.BATTERY_STATUS_CHARGING ||
                status == BatteryManager.BATTERY_STATUS_FULL ||
                plugged != 0
        } ?: false
        val stickyTempC = sticky?.let { intent ->
            val tenths = intent.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, -1)
            if (tenths > 0) tenths / 10.0f else null
        }
        val thermalSevere = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            runCatching {
                val pm = appContext.getSystemService(Context.POWER_SERVICE) as? PowerManager
                pm?.let { it.currentThermalStatus >= PowerManager.THERMAL_STATUS_SEVERE }
            }.getOrNull()
        } else {
            null
        }
        return PowerThermalSnapshot(
            batteryPct = batteryPct,
            charging = charging,
            thermalSevere = thermalSevere,
            liveTempC = runCatching { liveThermalTempProvider() }.getOrNull(),
            stickyBatteryTempC = stickyTempC,
        )
    }

    private fun NetworkCapabilities.toSnapshot(): NetworkCapabilitiesSnapshot =
        NetworkCapabilitiesSnapshot(
            hasInternet = hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET),
            isValidated = hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED),
            isNotMetered = hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED),
            hasWifi = hasTransport(NetworkCapabilities.TRANSPORT_WIFI),
            hasEthernet = hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET),
            hasCellular = hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR),
            hasVpn = hasTransport(NetworkCapabilities.TRANSPORT_VPN),
        )
}
