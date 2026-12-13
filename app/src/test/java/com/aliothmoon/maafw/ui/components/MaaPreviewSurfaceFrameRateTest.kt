package com.aliothmoon.maafw.ui.components

import android.os.Build
import android.view.Surface
import io.mockk.every
import io.mockk.mockk
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class MaaPreviewSurfaceFrameRateTest {

    @Test
    fun `skips frame rate hint below API 30`() {
        val surface = mockk<Surface>()
        every { surface.isValid } returns true
        var applied = 0

        val ok = applyPreviewFrameRateHint(
            surface = surface,
            sdkInt = Build.VERSION_CODES.Q,
            applyHint = { applied++ },
        )

        assertFalse(ok)
        assertEquals(0, applied)
    }

    @Test
    fun `skips when surface is null or invalid`() {
        val invalidSurface = mockk<Surface>()
        every { invalidSurface.isValid } returns false
        var applied = 0

        assertFalse(
            applyPreviewFrameRateHint(
                surface = null,
                sdkInt = Build.VERSION_CODES.R,
                applyHint = { applied++ },
            ),
        )
        assertFalse(
            applyPreviewFrameRateHint(
                surface = invalidSurface,
                sdkInt = Build.VERSION_CODES.R,
                applyHint = { applied++ },
            ),
        )
        assertEquals(0, applied)
    }

    @Test
    fun `applies frame rate hint on API 30 plus for valid surface`() {
        val surface = mockk<Surface>()
        every { surface.isValid } returns true
        val received = mutableListOf<Surface>()

        val ok = applyPreviewFrameRateHint(
            surface = surface,
            sdkInt = Build.VERSION_CODES.R,
            applyHint = { received += it },
        )

        assertTrue(ok)
        assertEquals(listOf(surface), received)
        assertEquals(60f, PREVIEW_TARGET_FRAME_RATE_HZ, 0.001f)
    }

    @Test
    fun `swallows runtime exception from platform setFrameRate`() {
        val surface = mockk<Surface>()
        every { surface.isValid } returns true

        val ok = applyPreviewFrameRateHint(
            surface = surface,
            sdkInt = Build.VERSION_CODES.TIRAMISU,
            applyHint = { throw IllegalStateException("surface released concurrently") },
        )

        assertFalse(ok)
    }
}
