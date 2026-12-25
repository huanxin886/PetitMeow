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
}
