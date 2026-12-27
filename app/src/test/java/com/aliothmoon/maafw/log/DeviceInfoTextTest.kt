package com.aliothmoon.maafw.log

import android.os.BatteryManager
import android.os.PowerManager
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.time.ZoneId
import java.time.ZonedDateTime

class DeviceInfoTextTest {

    @Test
    fun `renders all device info sections and fields`() {
        val text = DeviceInfoText.render(info())

        assertTrue("=== MaaFwApp Device & App Info ===" in text)
        assertTrue("--- Device ---" in text)
        assertEquals("Export Time : 2026-08-26 10:30:00.000 (+0800)", text.lines()[2])
        assertTrue("App         : com.example.app" in text.lines())
        assertTrue("Version     : 1.2.3 (45) debug" in text.lines())
        assertTrue("MaaFwApp    : 0.9.2-alpha.7" in text.lines())
        assertTrue("Framework   : v5.12.3" in text.lines())
        assertTrue("Build Inference: ncnn" in text.lines())
        assertFalse(text.lines().any { it.startsWith("Runtime Infer") })
        assertTrue("Device      : Google Pixel" in text.lines())
        assertTrue("Android     : 16 (API 36)" in text.lines())
        assertTrue("Screen      : 1920 x 1080 @ 120Hz (density 480dpi)" in text.lines())
        assertTrue("RAM         : 8.0 GB total, 1.5 GB free" in text.lines())
        assertTrue("ExternalDir : raw=/ext (state=mounted, rootDir=/ext)" in text.lines())
        assertTrue("Storage     : 20.0 GB usable / 128.0 GB total" in text.lines())
        assertTrue("Internal    : 12.0 GB usable / 64.0 GB total (/data/files)" in text.lines())
        assertTrue("Exact Alarm : allowed" in text.lines())
        assertTrue("SELinux     : enforcing" in text.lines())
    }

    @Test
    fun `failed collectors remain readable`() {
        val text = DeviceInfoText.render(info(screen = "unknown", memory = "unknown", selinux = "unknown"))

        assertTrue("Screen      : unknown" in text.lines())
        assertTrue("RAM         : unknown" in text.lines())
        assertTrue("SELinux     : unknown" in text.lines())
    }

    @Test
    fun `build without the framework version lock still renders the row`() {
        val text = DeviceInfoText.render(info(frameworkVersion = ""))

        assertTrue("Framework   : unknown" in text.lines())
    }

    @Test
    fun `renders runtime inference configuration alongside build inference backend without breaking header alignment`() {
        val text = DeviceInfoText.render(
            info(
                inferenceBackend = "onnx",
                runtimeInferenceEp = "ncnn",
                experimentalMobileModels = true,
            ),
        )
        val lines = text.lines()

        assertEquals("Export Time : 2026-08-26 10:30:00.000 (+0800)", lines[2])
        val buildIdx = lines.indexOf("Build Inference: onnx")
        val runtimeIdx = lines.indexOf("Runtime Infer  : inferenceEp=ncnn, mobileExp=true")
        assertTrue("Build Inference row must exist", buildIdx > 2)
        assertEquals(buildIdx + 1, runtimeIdx)
    }

    @Test
    fun `appends battery, thermal, and log dropped rows after SELinux while keeping Export Time at line 2`() {
        val text = DeviceInfoText.render(
            info(
                battery = "82% (charging, 36.5C)",
                thermal = "LIGHT (36.5C)",
                appLogDropped = 17L,
            ),
        )
        val lines = text.lines()

        assertEquals("Export Time : 2026-08-26 10:30:00.000 (+0800)", lines[2])
        val selinuxIdx = lines.indexOf("SELinux     : enforcing")
        val batteryIdx = lines.indexOf("Battery     : 82% (charging, 36.5C)")
        val thermalIdx = lines.indexOf("Thermal     : LIGHT (36.5C)")
        val droppedIdx = lines.indexOf("Log Dropped : 17")
        val footerIdx = lines.indexOfLast { it == "=".repeat(60) }

        assertTrue("SELinux row must exist", selinuxIdx > 2)
        assertEquals(selinuxIdx + 1, batteryIdx)
        assertEquals(batteryIdx + 1, thermalIdx)
        assertEquals(thermalIdx + 1, droppedIdx)
        assertEquals(droppedIdx + 1, footerIdx)

        // 显式传 0 应正常渲染，缺省 null 则省略可选行
        val zeroDroppedLines = DeviceInfoText.render(info(appLogDropped = 0L)).lines()
        assertEquals("Export Time : 2026-08-26 10:30:00.000 (+0800)", zeroDroppedLines[2])
        assertTrue("Log Dropped : 0" in zeroDroppedLines)
        assertFalse(zeroDroppedLines.any { it.startsWith("Battery     :") })
        assertFalse(zeroDroppedLines.any { it.startsWith("Thermal     :") })
    }

    @Test
    fun `DeviceRuntimeMetricsSampler pure helpers parse battery, thermal, memory and bus fallback cleanly`() {
        assertEquals(85, DeviceRuntimeMetricsSampler.computeBatteryPct(85, 100))
        assertEquals(100, DeviceRuntimeMetricsSampler.computeBatteryPct(120, 100))
        assertNull(DeviceRuntimeMetricsSampler.computeBatteryPct(-1, 100))
        assertNull(DeviceRuntimeMetricsSampler.computeBatteryPct(50, 0))

        assertEquals(true, DeviceRuntimeMetricsSampler.parseCharging(BatteryManager.BATTERY_STATUS_CHARGING, 0))
        assertEquals(true, DeviceRuntimeMetricsSampler.parseCharging(BatteryManager.BATTERY_STATUS_FULL, BatteryManager.BATTERY_PLUGGED_AC))
        assertEquals(false, DeviceRuntimeMetricsSampler.parseCharging(BatteryManager.BATTERY_STATUS_DISCHARGING, 0))
        assertEquals(false, DeviceRuntimeMetricsSampler.parseCharging(BatteryManager.BATTERY_STATUS_NOT_CHARGING, 0))
        assertNull(DeviceRuntimeMetricsSampler.parseCharging(-1, -1))

        assertEquals(38.4f, DeviceRuntimeMetricsSampler.parseBatteryTempC(384)!!, 0.001f)
        assertNull(DeviceRuntimeMetricsSampler.parseBatteryTempC(0))
        assertNull(DeviceRuntimeMetricsSampler.parseBatteryTempC(-10))

        assertEquals("NONE", DeviceRuntimeMetricsSampler.mapThermalStatus(PowerManager.THERMAL_STATUS_NONE))
        assertEquals("LIGHT", DeviceRuntimeMetricsSampler.mapThermalStatus(PowerManager.THERMAL_STATUS_LIGHT))
        assertEquals("MODERATE", DeviceRuntimeMetricsSampler.mapThermalStatus(PowerManager.THERMAL_STATUS_MODERATE))
        assertEquals("SEVERE", DeviceRuntimeMetricsSampler.mapThermalStatus(PowerManager.THERMAL_STATUS_SEVERE))
        assertEquals("CRITICAL", DeviceRuntimeMetricsSampler.mapThermalStatus(PowerManager.THERMAL_STATUS_CRITICAL))
        assertEquals("EMERGENCY", DeviceRuntimeMetricsSampler.mapThermalStatus(PowerManager.THERMAL_STATUS_EMERGENCY))
        assertEquals("SHUTDOWN", DeviceRuntimeMetricsSampler.mapThermalStatus(PowerManager.THERMAL_STATUS_SHUTDOWN))
        assertNull(DeviceRuntimeMetricsSampler.mapThermalStatus(-1))
        assertNull(DeviceRuntimeMetricsSampler.mapThermalStatus(99))

        val snap = DeviceRuntimeMetricsSampler.resolveSnapshot(
            batteryLevel = 64,
            batteryScale = 100,
            batteryStatus = BatteryManager.BATTERY_STATUS_DISCHARGING,
            batteryPlugged = 0,
            batteryTempTenthsC = -1,
            liveThermalTempC = 41.2f,
            thermalStatusCode = PowerManager.THERMAL_STATUS_MODERATE,
            availMemBytes = 2048L * 1024L * 1024L,
            totalMemBytes = 8192L * 1024L * 1024L,
            lowMemory = false,
        )
        assertEquals(64, snap.batteryPct)
        assertEquals(false, snap.charging)
        assertEquals(41.2f, snap.batteryTempC!!, 0.001f)
        assertEquals("MODERATE", snap.thermalStatus)
        assertEquals(2048L, snap.availMemMb)
        assertEquals(false, snap.lowMemory)
        assertEquals("64% (discharging, 41.2C)", DeviceRuntimeMetricsSampler.formatBatterySummary(snap))
        assertEquals("MODERATE (41.2C)", DeviceRuntimeMetricsSampler.formatThermalSummary(snap))

        val emptySnap = DeviceRuntimeMetricsSampler.resolveSnapshot(
            availMemBytes = 0L,
            totalMemBytes = 0L,
            lowMemory = false,
        )
        assertNull(emptySnap.batteryPct)
        assertNull(emptySnap.charging)
        assertNull(emptySnap.batteryTempC)
        assertNull(emptySnap.thermalStatus)
        assertNull(emptySnap.availMemMb)
        assertNull(emptySnap.lowMemory)
        assertNull(DeviceRuntimeMetricsSampler.formatBatterySummary(emptySnap))
        assertNull(DeviceRuntimeMetricsSampler.formatThermalSummary(emptySnap))
    }

    private fun info(
        screen: String = "1920 x 1080 @ 120Hz (density 480dpi)",
        memory: String = "8.0 GB total, 1.5 GB free",
        selinux: String = "enforcing",
        frameworkVersion: String = "v5.12.3",
        inferenceBackend: String = "ncnn",
        runtimeInferenceEp: String? = null,
        experimentalMobileModels: Boolean? = null,
        battery: String? = null,
        thermal: String? = null,
        appLogDropped: Long? = null,
    ) = DeviceInfo(
        exportTime = ZonedDateTime.of(2026, 8, 26, 10, 30, 0, 0, ZoneId.of("+08:00")),
        applicationId = "com.example.app",
        versionName = "1.2.3",
        versionCode = 45,
        buildType = "debug",
        appVersion = "0.9.2-alpha.7",
        frameworkVersion = frameworkVersion,
        inferenceBackend = inferenceBackend,
        runtimeInferenceEp = runtimeInferenceEp,
        experimentalMobileModels = experimentalMobileModels,
        device = "Google Pixel",
        android = "16 (API 36)",
        securityPatch = "2026-08-05",
        abi = "arm64-v8a, armeabi-v7a",
        screen = screen,
        memory = memory,
        externalDir = "raw=/ext (state=mounted, rootDir=/ext)",
        storage = "20.0 GB usable / 128.0 GB total",
        internalStorage = "12.0 GB usable / 64.0 GB total (/data/files)",
        batteryOptimization = "NOT ignored (schedule may be killed)",
        exactAlarm = "allowed",
        selinux = selinux,
        battery = battery,
        thermal = thermal,
        appLogDropped = appLogDropped,
    )
}
