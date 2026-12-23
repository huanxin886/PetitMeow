package com.aliothmoon.maafw.ui.settings

import com.aliothmoon.maafw.update.resolveEffectiveHotfixVersion
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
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
    fun `resolveEffectiveHotfixVersion prioritizes installed version then project version then fallback`() {
        assertEquals(
            "0.3.11",
            resolveEffectiveHotfixVersion(
                projectVersion = "0.3.11",
                installedHotfixVersion = null,
                fallbackVersion = "0.3.10",
            ),
        )
        assertEquals(
            "0.3.12",
            resolveEffectiveHotfixVersion(
                projectVersion = "0.3.11",
                installedHotfixVersion = "  0.3.12  ",
                fallbackVersion = "0.3.10",
            ),
        )
        assertEquals(
            "0.3.10",
            resolveEffectiveHotfixVersion(
                projectVersion = "   ",
                installedHotfixVersion = "",
                fallbackVersion = "0.3.10",
            ),
        )
    }
}
