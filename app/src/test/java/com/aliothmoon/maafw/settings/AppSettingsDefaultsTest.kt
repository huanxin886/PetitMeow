package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.update.AutoDownloadPolicy
import com.aliothmoon.maafw.update.UpdateSource
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Test

class AppSettingsDefaultsTest {

    @Test
    fun `app settings defaults to github update source with auto updates disabled`() {
        val defaults = AppSettings()
        assertEquals("GITHUB", defaults.updateSource)
        assertEquals("false", defaults.autoCheckUpdate)
        assertEquals("OFF", defaults.autoDownloadUpdate)
        assertEquals("false", defaults.telemetryEnabled)
        assertEquals("false", defaults.telemetryAttachScreenshots)
        assertEquals("", defaults.telemetryPolicyVersion)
        assertEquals("0", defaults.telemetryConfirmedAtMs)
        assertFalse(defaults.hasValidTelemetryConsent())
        assertFalse(defaults.isTelemetryEffectivelyEnabled())
        assertEquals("true", defaults.volumeKeyEmergencyStop)
        assertEquals("false", defaults.blackScreensaverAutoEnabled)
    }

    @Test
    fun `M-08 every AppSettings schema property is actively wired in AppSettingsManager with zero dead keys`() {
        var dir = java.io.File(System.getProperty("user.dir") ?: ".").absoluteFile
        repeat(4) {
            if (java.io.File(dir, "app/src/main/java/com/aliothmoon/maafw/settings/AppSettingsManager.kt").isFile) return@repeat
            dir = dir.parentFile ?: return@repeat
        }
        val managerSrc = java.io.File(dir, "app/src/main/java/com/aliothmoon/maafw/settings/AppSettingsManager.kt")
            .readText(Charsets.UTF_8)
        val settingsSrc = java.io.File(dir, "app/src/main/java/com/aliothmoon/maafw/settings/AppSettings.kt")
            .readText(Charsets.UTF_8)
        val propNames = Regex("""\bval\s+([A-Za-z0-9_]+)\s*:\s*String\b""")
            .findAll(settingsSrc)
            .map { it.groupValues[1] }
            .toList()
        org.junit.Assert.assertTrue("Expected AppSettings schema keys", propNames.isNotEmpty())
        assertFalse("Redundant datasetCaptureEnabled key must be removed", "datasetCaptureEnabled" in propNames)
        for (prop in propNames) {
            org.junit.Assert.assertTrue(
                "Dead AppSettings schema key '$prop' is not referenced in AppSettingsManager.kt",
                managerSrc.contains(prop),
            )
        }
    }

    @Test
    fun `update panel defaults to github with mirrorchyan disabled and auto updates off`() {
        val panel = UpdatePanelState()
        assertEquals(UpdateSource.GITHUB, panel.updateSource)
        assertFalse(panel.mirrorchyanAvailable)
        assertFalse(panel.autoCheckUpdate)
        assertEquals(AutoDownloadPolicy.OFF, panel.autoDownloadPolicy)
    }

    @Test
    fun `parseUpdateSource keeps known values and falls back unknown values to github`() {
        assertEquals(UpdateSource.GITHUB, AppSettingsManager.parseUpdateSource("GITHUB"))
        assertEquals(UpdateSource.MIRRORCHYAN, AppSettingsManager.parseUpdateSource("MIRRORCHYAN"))
        assertEquals(UpdateSource.GITHUB, AppSettingsManager.parseUpdateSource(""))
        assertEquals(UpdateSource.GITHUB, AppSettingsManager.parseUpdateSource("LEGACY_UNKNOWN"))
    }

    @Test
    fun `themeStyle defaults to DEFAULT and generically self-heals retired or invalid persisted values`() {
        assertEquals("DEFAULT", AppSettings().themeStyle)

        // Valid canonical values and unset empty string require no rewrite
        org.junit.Assert.assertNull(AppSettingsManager.themeStyleSelfHealTarget(""))
        org.junit.Assert.assertNull(AppSettingsManager.themeStyleSelfHealTarget("DEFAULT"))
        org.junit.Assert.assertNull(AppSettingsManager.themeStyleSelfHealTarget("ARC"))

        // Retired, unknown, or non-canonical values self-heal cleanly to canonical enum names
        assertEquals("DEFAULT", AppSettingsManager.themeStyleSelfHealTarget("RETIRED_STYLE"))
        assertEquals("DEFAULT", AppSettingsManager.themeStyleSelfHealTarget("UNKNOWN_THEME"))
        assertEquals("DEFAULT", AppSettingsManager.themeStyleSelfHealTarget("  DEFAULT  "))
        assertEquals("ARC", AppSettingsManager.themeStyleSelfHealTarget("  ARC  "))
    }

    @Test
    fun `pr1926 telemetry consent requires policy version 1_0 and positive timestamp while defaulting strictly off`() {
        assertEquals("1.0", AppSettings.TELEMETRY_POLICY_VERSION)

        // 1. 默认关闭且无有效同意
        val defaults = AppSettings()
        assertEquals("false", defaults.telemetryEnabled)
        assertEquals("false", defaults.telemetryAttachScreenshots)
        assertEquals("", defaults.telemetryPolicyVersion)
        assertEquals("0", defaults.telemetryConfirmedAtMs)
        assertFalse(defaults.hasValidTelemetryConsent())
        assertFalse(defaults.isTelemetryEffectivelyEnabled())

        // 2. 缺版本、旧版本、非正时间戳或非法字符串均判定无效，即使 telemetryEnabled="true" 也不生效
        val invalidCases = listOf(
            "" to "1766000000000",
            "0.9" to "1766000000000",
            "1.0" to "0",
            "1.0" to "-5",
            "1.0" to "not-a-number",
            "1.0" to "",
            "2.0" to "1766000000000",
        )
        for ((version, ts) in invalidCases) {
            val s = AppSettings(
                telemetryEnabled = "true",
                telemetryPolicyVersion = version,
                telemetryConfirmedAtMs = ts,
            )
            assertFalse("Expected invalid consent for version='$version' ts='$ts'", s.hasValidTelemetryConsent())
            assertFalse("Unconsented telemetry must remain disabled for version='$version' ts='$ts'", s.isTelemetryEffectivelyEnabled())
        }

        // 3. 版本匹配 "1.0" 且时间戳为正：consent 有效，但主开关仍须显式开启
        val consentedOff = AppSettings(
            telemetryEnabled = "false",
            telemetryPolicyVersion = AppSettings.TELEMETRY_POLICY_VERSION,
            telemetryConfirmedAtMs = "1766000000000",
        )
        org.junit.Assert.assertTrue(consentedOff.hasValidTelemetryConsent())
        assertFalse(consentedOff.isTelemetryEffectivelyEnabled())

        val consentedOn = consentedOff.copy(telemetryEnabled = "true")
        org.junit.Assert.assertTrue(consentedOn.hasValidTelemetryConsent())
        org.junit.Assert.assertTrue(consentedOn.isTelemetryEffectivelyEnabled())

        // 4. Long 重载边界校验
        org.junit.Assert.assertTrue(AppSettings.hasValidTelemetryConsent("1.0", 1_766_000_000_000L))
        assertFalse(AppSettings.hasValidTelemetryConsent("1.0", 0L))
        assertFalse(AppSettings.hasValidTelemetryConsent("1.0", -1L))
        assertFalse(AppSettings.hasValidTelemetryConsent("0.9", 1_766_000_000_000L))
        assertFalse(AppSettings.hasValidTelemetryConsent(null, 1_766_000_000_000L))

        // 5. 隐私同意记录严禁进入跨设备导出白名单
        val portableKeys = AppSettingsManager.portableSettingKeyNames()
        assertFalse(AppSettingsSchema.telemetryEnabled.name in portableKeys)
        assertFalse(AppSettingsSchema.telemetryPolicyVersion.name in portableKeys)
        assertFalse(AppSettingsSchema.telemetryConfirmedAtMs.name in portableKeys)
    }
}
