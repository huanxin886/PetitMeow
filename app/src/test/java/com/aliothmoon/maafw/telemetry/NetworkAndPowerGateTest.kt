package com.aliothmoon.maafw.telemetry

import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.os.BatteryManager
import io.mockk.every
import io.mockk.mockk
import okhttp3.OkHttpClient
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.IOException
import java.net.InetSocketAddress
import java.net.Proxy
import java.net.ProxySelector
import java.net.SocketAddress
import java.net.URI
import java.util.concurrent.TimeUnit

class NetworkAndPowerGateTest {

    @Test
    fun `TelemetryRetryPolicy parses clamped non-negative seconds on 429 and 503 with overflow protection`() {
        val fallback = 1_500L

        // 429 / 503 合法整数秒：钳位到 1_000L..30_000L
        assertEquals(1_000L, TelemetryRetryPolicy.resolveRetryDelayMs(429, "0", fallback))
        assertEquals(1_000L, TelemetryRetryPolicy.resolveRetryDelayMs(429, "1", fallback))
        assertEquals(5_000L, TelemetryRetryPolicy.resolveRetryDelayMs(429, "5", fallback))
        assertEquals(12_000L, TelemetryRetryPolicy.resolveRetryDelayMs(503, " 12 ", fallback))
        assertEquals(7_000L, TelemetryRetryPolicy.resolveRetryDelayMs(503, "0007", fallback))
        assertEquals(30_000L, TelemetryRetryPolicy.resolveRetryDelayMs(429, "30", fallback))
        assertEquals(30_000L, TelemetryRetryPolicy.resolveRetryDelayMs(503, "120", fallback))

        // Long / 毫秒乘法溢出保护：直接安全钳位到 30_000L
        assertEquals(30_000L, TelemetryRetryPolicy.resolveRetryDelayMs(429, Long.MAX_VALUE.toString(), fallback))
        assertEquals(30_000L, TelemetryRetryPolicy.resolveRetryDelayMs(429, "9223372036854776", fallback))
        assertEquals(
            30_000L,
            TelemetryRetryPolicy.resolveRetryDelayMs(503, "99999999999999999999999999999999", fallback),
        )

        // 缺省 / 负值 / 带正号 / 小数 / HTTP-date / 非法字符 / 全角数字一律回退 fallback
        val fallbackCases = listOf(
            null,
            "",
            "   ",
            "-1",
            "-30",
            "+5",
            "1.5",
            "Wed, 21 Oct 2026 07:28:00 GMT",
            "soon",
            "\uFF15",
        )
        for (raw in fallbackCases) {
            assertEquals(
                "Expected fallback for Retry-After=$raw on 429",
                fallback,
                TelemetryRetryPolicy.resolveRetryDelayMs(429, raw, fallback),
            )
            assertEquals(
                "Expected fallback for Retry-After=$raw on 503",
                2_000L,
                TelemetryRetryPolicy.resolveRetryDelayMs(503, raw, 2_000L),
            )
        }

        // 非 429/503 状态码不解析 Retry-After，直接回退 fallback
        for (status in listOf(200, 400, 500, 502, 504)) {
            assertEquals(
                "Status $status must ignore Retry-After",
                fallback,
                TelemetryRetryPolicy.resolveRetryDelayMs(status, "10", fallback),
            )
        }
        assertEquals(0L, TelemetryRetryPolicy.resolveRetryDelayMs(500, null, -100L))
    }

    @Test
    fun `TelemetryHttpClient deriveShortTimeoutClient applies short timeouts while preserving pool and system proxy`() {
        val customSelector = object : ProxySelector() {
            override fun select(uri: URI?): List<Proxy> = listOf(Proxy.NO_PROXY)
            override fun connectFailed(uri: URI?, sa: SocketAddress?, ioe: IOException?) = Unit
        }
        val explicitProxy = Proxy(Proxy.Type.HTTP, InetSocketAddress.createUnresolved("127.0.0.1", 7890))
        val parentWithSelector = OkHttpClient.Builder()
            .connectTimeout(30, TimeUnit.SECONDS)
            .readTimeout(60, TimeUnit.SECONDS)
            .writeTimeout(60, TimeUnit.SECONDS)
            .proxySelector(customSelector)
            .build()

        val derivedFromSelector = TelemetryHttpClient.deriveShortTimeoutClient(parentWithSelector)
        assertEquals(10_000, derivedFromSelector.connectTimeoutMillis)
        assertEquals(15_000, derivedFromSelector.readTimeoutMillis)
        assertEquals(15_000, derivedFromSelector.writeTimeoutMillis)
        assertEquals(20_000, derivedFromSelector.callTimeoutMillis)
        assertSame(parentWithSelector.connectionPool, derivedFromSelector.connectionPool)
        assertSame(customSelector, derivedFromSelector.proxySelector)
        assertNull(derivedFromSelector.proxy)

        val parentWithProxy = OkHttpClient.Builder()
            .connectTimeout(30, TimeUnit.SECONDS)
            .proxy(explicitProxy)
            .build()
        val derivedFromProxy = TelemetryHttpClient.deriveShortTimeoutClient(parentWithProxy)
        assertSame(parentWithProxy.connectionPool, derivedFromProxy.connectionPool)
        assertSame(explicitProxy, derivedFromProxy.proxy)

        val customDerived = TelemetryHttpClient.deriveShortTimeoutClient(
            parent = parentWithSelector,
            connectTimeoutMs = 3_000L,
            readTimeoutMs = 4_000L,
            writeTimeoutMs = 5_000L,
            callTimeoutMs = 6_000L,
        )
        assertEquals(3_000, customDerived.connectTimeoutMillis)
        assertEquals(4_000, customDerived.readTimeoutMillis)
        assertEquals(5_000, customDerived.writeTimeoutMillis)
        assertEquals(6_000, customDerived.callTimeoutMillis)
    }

    @Test
    fun `evaluateNetworkAndPowerGate handles VPN-safe domestic Wi-Fi, cellular, metered hotspot, and offline accurately`() {
        val healthyPower = PowerThermalSnapshot(batteryPct = 80, charging = false, thermalSevere = false, liveTempC = 35.0f)

        // 1) 离线或无互联网能力 -> 暂停
        assertPause(
            UploadGatePauseReason.OFFLINE,
            evaluateNetworkAndPowerGate(ConnectivitySnapshot(active = null), healthyPower),
        )
        assertPause(
            UploadGatePauseReason.OFFLINE,
            evaluateNetworkAndPowerGate(
                ConnectivitySnapshot(active = NetworkCapabilitiesSnapshot(hasInternet = false, hasWifi = true, isNotMetered = true)),
                healthyPower,
            ),
        )

        // 2) 非 VPN：不计费 Wi-Fi / 以太网放行；蜂窝与计费热点暂停
        assertAllow(
            evaluateNetworkAndPowerGate(
                ConnectivitySnapshot(active = NetworkCapabilitiesSnapshot(hasWifi = true, isNotMetered = true, isValidated = true)),
                healthyPower,
            ),
        )
        assertAllow(
            evaluateNetworkAndPowerGate(
                ConnectivitySnapshot(active = NetworkCapabilitiesSnapshot(hasEthernet = true, isNotMetered = true)),
                healthyPower,
            ),
        )
        assertPause(
            UploadGatePauseReason.CELLULAR_OR_METERED,
            evaluateNetworkAndPowerGate(
                ConnectivitySnapshot(active = NetworkCapabilitiesSnapshot(hasCellular = true, isNotMetered = false)),
                healthyPower,
            ),
        )
        assertPause(
            UploadGatePauseReason.CELLULAR_OR_METERED,
            evaluateNetworkAndPowerGate(
                ConnectivitySnapshot(active = NetworkCapabilitiesSnapshot(hasWifi = true, isNotMetered = false)),
                healthyPower,
            ),
        )

        // 3) VPN + 国内未通过 gstatic 校验（isValidated=false）的不计费底层 Wi-Fi -> 必须放行！
        val vpnActive = NetworkCapabilitiesSnapshot(
            hasInternet = true,
            isValidated = true,
            isNotMetered = false,
            hasVpn = true,
        )
        val unvalidatedDomesticWifi = NetworkCapabilitiesSnapshot(
            hasInternet = true,
            isValidated = false,
            isNotMetered = true,
            hasWifi = true,
        )
        assertAllow(
            evaluateNetworkAndPowerGate(
                ConnectivitySnapshot(
                    active = vpnActive,
                    allNetworks = listOf(vpnActive, unvalidatedDomesticWifi),
                ),
                healthyPower,
            ),
        )

        // 4) VPN + 已校验以太网 -> 放行
        val validatedEthernet = NetworkCapabilitiesSnapshot(
            hasInternet = true,
            isValidated = true,
            isNotMetered = true,
            hasEthernet = true,
        )
        assertAllow(
            evaluateNetworkAndPowerGate(
                ConnectivitySnapshot(
                    active = vpnActive,
                    allNetworks = listOf(vpnActive, validatedEthernet),
                ),
                healthyPower,
            ),
        )

        // 5) VPN + 纯蜂窝 -> 暂停
        val validatedCellular = NetworkCapabilitiesSnapshot(
            hasInternet = true,
            isValidated = true,
            isNotMetered = false,
            hasCellular = true,
        )
        assertPause(
            UploadGatePauseReason.VPN_WITHOUT_UNMETERED_LAN,
            evaluateNetworkAndPowerGate(
                ConnectivitySnapshot(
                    active = vpnActive,
                    allNetworks = listOf(vpnActive, validatedCellular),
                ),
                healthyPower,
            ),
        )

        // 6) VPN + 已校验蜂窝 + 残留未校验 Wi-Fi：优先已校验底层网络 -> 判定为蜂窝并暂停
        assertPause(
            UploadGatePauseReason.VPN_WITHOUT_UNMETERED_LAN,
            evaluateNetworkAndPowerGate(
                ConnectivitySnapshot(
                    active = vpnActive,
                    allNetworks = listOf(vpnActive, validatedCellular, unvalidatedDomesticWifi),
                ),
                healthyPower,
            ),
        )

        // 7) VPN + 计费 Wi-Fi 热点 / 空 allNetworks / 无互联网能力底层 Wi-Fi -> 暂停
        val meteredWifi = NetworkCapabilitiesSnapshot(
            hasInternet = true,
            isValidated = true,
            isNotMetered = false,
            hasWifi = true,
        )
        assertPause(
            UploadGatePauseReason.VPN_WITHOUT_UNMETERED_LAN,
            evaluateNetworkAndPowerGate(
                ConnectivitySnapshot(active = vpnActive, allNetworks = listOf(vpnActive, meteredWifi)),
                healthyPower,
            ),
        )
        assertPause(
            UploadGatePauseReason.VPN_WITHOUT_UNMETERED_LAN,
            evaluateNetworkAndPowerGate(
                ConnectivitySnapshot(active = vpnActive, allNetworks = emptyList()),
                healthyPower,
            ),
        )
        assertPause(
            UploadGatePauseReason.VPN_WITHOUT_UNMETERED_LAN,
            evaluateNetworkAndPowerGate(
                ConnectivitySnapshot(
                    active = vpnActive,
                    allNetworks = listOf(vpnActive, unvalidatedDomesticWifi.copy(hasInternet = false)),
                ),
                healthyPower,
            ),
        )
    }

    @Test
    fun `evaluateNetworkAndPowerGate enforces low-battery and API 28-safe thermal guardrails`() {
        val unmeteredWifi = ConnectivitySnapshot(
            active = NetworkCapabilitiesSnapshot(hasWifi = true, isNotMetered = true, isValidated = true),
        )

        // 低电未充 (<15%) -> 暂停；充电中或恰好 15% -> 放行
        assertPause(
            UploadGatePauseReason.LOW_BATTERY,
            evaluateNetworkAndPowerGate(unmeteredWifi, PowerThermalSnapshot(batteryPct = 14, charging = false)),
        )
        assertAllow(
            evaluateNetworkAndPowerGate(unmeteredWifi, PowerThermalSnapshot(batteryPct = 14, charging = true)),
        )
        assertAllow(
            evaluateNetworkAndPowerGate(unmeteredWifi, PowerThermalSnapshot(batteryPct = 15, charging = false)),
        )
        assertAllow(
            evaluateNetworkAndPowerGate(unmeteredWifi, PowerThermalSnapshot(batteryPct = null, charging = false)),
        )

        // API 29+ PowerManager.THERMAL_STATUS_SEVERE -> 暂停
        assertPause(
            UploadGatePauseReason.THERMAL_SEVERE,
            evaluateNetworkAndPowerGate(
                unmeteredWifi,
                PowerThermalSnapshot(batteryPct = 90, charging = true, thermalSevere = true, liveTempC = 34.0f),
            ),
        )

        // API 28 回退（thermalSevere = null）：优先 LiveThermalStatusBus，其次 sticky 电池温度，>= 45.0C 暂停
        assertPause(
            UploadGatePauseReason.THERMAL_HIGH_TEMP,
            evaluateNetworkAndPowerGate(
                unmeteredWifi,
                PowerThermalSnapshot(batteryPct = 90, charging = true, thermalSevere = null, liveTempC = 45.0f, stickyBatteryTempC = 38.0f),
            ),
        )
        assertAllow(
            evaluateNetworkAndPowerGate(
                unmeteredWifi,
                PowerThermalSnapshot(batteryPct = 90, charging = true, thermalSevere = null, liveTempC = 44.9f, stickyBatteryTempC = 47.0f),
            ),
        )
        assertPause(
            UploadGatePauseReason.THERMAL_HIGH_TEMP,
            evaluateNetworkAndPowerGate(
                unmeteredWifi,
                PowerThermalSnapshot(batteryPct = 90, charging = true, thermalSevere = null, liveTempC = null, stickyBatteryTempC = 45.2f),
            ),
        )
        assertAllow(
            evaluateNetworkAndPowerGate(
                unmeteredWifi,
                PowerThermalSnapshot(batteryPct = 90, charging = true, thermalSevere = null, liveTempC = null, stickyBatteryTempC = 40.0f),
            ),
        )
        assertPause(
            UploadGatePauseReason.THERMAL_HIGH_TEMP,
            evaluateNetworkAndPowerGate(
                unmeteredWifi,
                PowerThermalSnapshot(batteryPct = 90, charging = true, thermalSevere = null, liveTempC = Float.NaN, stickyBatteryTempC = 46.0f),
            ),
        )

        assertEquals(UploadGateDecision.ALLOW, OptimizeUploadGate.ALLOW_ALL.evaluate())
    }

    @Test
    fun `AndroidNetworkAndPowerGate samples ConnectivityManager and sticky battery without background polling`() {
        val vpnNet = mockk<Network>()
        val wifiNet = mockk<Network>()
        val vpnCaps = mockk<NetworkCapabilities> {
            every { hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET) } returns true
            every { hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED) } returns true
            every { hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED) } returns false
            every { hasTransport(NetworkCapabilities.TRANSPORT_WIFI) } returns false
            every { hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) } returns false
            every { hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) } returns false
            every { hasTransport(NetworkCapabilities.TRANSPORT_VPN) } returns true
        }
        val domesticWifiCaps = mockk<NetworkCapabilities> {
            every { hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET) } returns true
            every { hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED) } returns false
            every { hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED) } returns true
            every { hasTransport(NetworkCapabilities.TRANSPORT_WIFI) } returns true
            every { hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) } returns false
            every { hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) } returns false
            every { hasTransport(NetworkCapabilities.TRANSPORT_VPN) } returns false
        }
        val cm = mockk<ConnectivityManager> {
            every { activeNetwork } returns vpnNet
            @Suppress("DEPRECATION")
            every { allNetworks } returns arrayOf(vpnNet, wifiNet)
            every { getNetworkCapabilities(vpnNet) } returns vpnCaps
            every { getNetworkCapabilities(wifiNet) } returns domesticWifiCaps
        }

        fun batteryIntent(level: Int, scale: Int, status: Int, plugged: Int, tempTenths: Int): Intent = mockk {
            every { getIntExtra(BatteryManager.EXTRA_LEVEL, -1) } returns level
            every { getIntExtra(BatteryManager.EXTRA_SCALE, -1) } returns scale
            every { getIntExtra(BatteryManager.EXTRA_STATUS, -1) } returns status
            every { getIntExtra(BatteryManager.EXTRA_PLUGGED, 0) } returns plugged
            every { getIntExtra(BatteryManager.EXTRA_TEMPERATURE, -1) } returns tempTenths
        }

        var currentBattery = batteryIntent(
            level = 70,
            scale = 100,
            status = BatteryManager.BATTERY_STATUS_DISCHARGING,
            plugged = 0,
            tempTenths = 385,
        )
        val context = mockk<Context>(relaxed = true)
        every { context.applicationContext } returns context
        every { context.getSystemService(Context.CONNECTIVITY_SERVICE) } returns cm
        every { context.registerReceiver(null, any<IntentFilter>()) } answers { currentBattery }

        var liveTemp: Float? = null
        val gate = AndroidNetworkAndPowerGate(
            context = context,
            liveThermalTempProvider = { liveTemp },
        )

        // 1) VPN + 国内未校验 Wi-Fi + 电量 70% + 温度 38.5C -> 放行
        assertAllow(gate.evaluate())

        // 2) 低电 10% 未充 -> 暂停
        currentBattery = batteryIntent(10, 100, BatteryManager.BATTERY_STATUS_DISCHARGING, 0, 350)
        assertPause(UploadGatePauseReason.LOW_BATTERY, gate.evaluate())

        // 3) 低电 10% 充电中 -> 放行
        currentBattery = batteryIntent(10, 100, BatteryManager.BATTERY_STATUS_CHARGING, BatteryManager.BATTERY_PLUGGED_USB, 350)
        assertAllow(gate.evaluate())

        // 4) sticky 温度 46.0C（liveTemp=null）-> 回退暂停
        currentBattery = batteryIntent(80, 100, BatteryManager.BATTERY_STATUS_CHARGING, BatteryManager.BATTERY_PLUGGED_AC, 460)
        assertPause(UploadGatePauseReason.THERMAL_HIGH_TEMP, gate.evaluate())

        // 5) liveTemp 优先于 sticky 温度
        liveTemp = 40.0f
        assertAllow(gate.evaluate())
        liveTemp = 45.5f
        assertPause(UploadGatePauseReason.THERMAL_HIGH_TEMP, gate.evaluate())
    }

    private fun assertAllow(decision: UploadGateDecision) {
        assertTrue("Expected ALLOW, got $decision", decision.allowed)
        assertNull(decision.reason)
    }

    private fun assertPause(expected: UploadGatePauseReason, decision: UploadGateDecision) {
        assertFalse("Expected PAUSE($expected), got $decision", decision.allowed)
        assertEquals(expected, decision.reason)
    }
}
