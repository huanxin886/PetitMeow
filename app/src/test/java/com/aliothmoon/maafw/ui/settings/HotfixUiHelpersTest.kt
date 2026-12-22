package com.aliothmoon.maafw.ui.settings

import com.aliothmoon.maafw.project.HotfixSource
import com.aliothmoon.maafw.project.InstalledHotfixModelEntry
import com.aliothmoon.maafw.project.ModelHotfixInstalledMeta
import com.aliothmoon.maafw.settings.FakeAppSettingsGateway
import com.aliothmoon.maafw.update.UpdateSource
import com.aliothmoon.maafw.update.resolveEffectiveHotfixVersionAndSource
import com.aliothmoon.maafw.update.resolveEffectiveModelHotfixVersionAndSource
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.util.concurrent.atomic.AtomicBoolean

class HotfixUiHelpersTest {

    @Test
    fun `formatTransferBytes and formatTransferProgress cover B KB MB GB boundaries`() {
        assertEquals("0 B", formatTransferBytes(-10L))
        assertEquals("512 B", formatTransferBytes(512L))
        assertEquals("1.5 KB", formatTransferBytes(1536L))
        assertEquals("2.0 MB", formatTransferBytes(2L * 1024L * 1024L))
        assertEquals("1.50 GB", formatTransferBytes((1.5 * 1024 * 1024 * 1024).toLong()))

        assertEquals("1.0 KB / 2.0 KB", formatTransferProgress(1024L, 2048L))
        assertEquals("1.0 KB", formatTransferProgress(1024L, -1L))
    }

    @Test
    fun `tryAcquireWriteLock and releaseWriteLock prevent concurrent re-entry`() {
        val lock = AtomicBoolean(false)
        var working = false

        assertFalse(tryAcquireWriteLock(writeEnabled = false, writeLock = lock) { working = it })
        assertFalse(lock.get())
        assertFalse(working)

        assertTrue(tryAcquireWriteLock(writeEnabled = true, writeLock = lock) { working = it })
        assertTrue(lock.get())
        assertTrue(working)

        assertFalse(tryAcquireWriteLock(writeEnabled = true, writeLock = lock) { working = it })
        releaseWriteLock(writeLock = lock) { working = it }
        assertFalse(lock.get())
        assertFalse(working)
    }

    @Test
    fun `resolveEffectiveHotfixVersionAndSource and model counterpart prioritize installed version and RID`() {
        val settings = FakeAppSettingsGateway()

        val githubTarget = resolveEffectiveHotfixVersionAndSource(
            appSettings = settings,
            projectVersion = "0.3.11",
            installedHotfixVersion = null,
            fallbackVersion = "0.3.10",
        )
        assertEquals("0.3.11", githubTarget.effectiveVersion)
        assertEquals(UpdateSource.GITHUB, githubTarget.source)
        assertNull(githubTarget.mirrorchyanRid)

        settings.mirrorchyanHotfixRid.value = "  PetitMeowHotfix  "
        val mirrorTarget = resolveEffectiveHotfixVersionAndSource(
            appSettings = settings,
            projectVersion = "0.3.11",
            installedHotfixVersion = "0.3.12",
            fallbackVersion = "0.3.10",
        )
        assertEquals("0.3.12", mirrorTarget.effectiveVersion)
        assertEquals(UpdateSource.MIRRORCHYAN, mirrorTarget.source)
        assertEquals("PetitMeowHotfix", mirrorTarget.mirrorchyanRid)

        // overrideRid 为空串时优先于已存储 RID，回退 GitHub
        val clearedOverride = resolveEffectiveHotfixVersionAndSource(
            appSettings = settings,
            projectVersion = "0.3.11",
            overrideRid = "   ",
        )
        assertEquals(UpdateSource.GITHUB, clearedOverride.source)
        assertNull(clearedOverride.mirrorchyanRid)

        // 模型基线版本：优先已安装 Mirror酱 模型的最高 semver，本地非 semver 或 GitHub 单模型不误抬升基线
        settings.mirrorchyanModelRid.value = "PetitMeowModels"
        val installedMeta = ModelHotfixInstalledMeta(
            updatedAtUtc = "2026-12-22T00:00:00Z",
            installedModels = mapOf(
                "fish_det_int8" to InstalledHotfixModelEntry(
                    id = "fish_det_int8",
                    role = "fish_shadow_detector_int8",
                    group = "fishing",
                    relativePath = "model/detect/fishing/fish_det_int8.onnx",
                    precision = "int8",
                    version = "0.3.13",
                    sizeBytes = 100L,
                    sha256 = "a".repeat(64),
                    source = HotfixSource.MIRRORCHYAN.wire,
                    installedAtUtc = "2026-12-22T00:00:00Z",
                ),
            ),
        )
        val modelTarget = resolveEffectiveModelHotfixVersionAndSource(
            appSettings = settings,
            projectVersion = "0.3.11",
            installedMeta = installedMeta,
        )
        assertEquals("0.3.13", modelTarget.effectiveVersion)
        assertEquals(UpdateSource.MIRRORCHYAN, modelTarget.source)
        assertEquals("PetitMeowModels", modelTarget.mirrorchyanRid)
    }
}
