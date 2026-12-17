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
            applyHint = { _, _ -> applied++ },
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
                applyHint = { _, _ -> applied++ },
            ),
        )
        assertFalse(
            applyPreviewFrameRateHint(
                surface = invalidSurface,
                sdkInt = Build.VERSION_CODES.R,
                applyHint = { _, _ -> applied++ },
            ),
        )
        assertEquals(0, applied)
    }

    @Test
    fun `applies frame rate hint on API 30 plus for valid surface including 120Hz`() {
        val surface = mockk<Surface>()
        every { surface.isValid } returns true
        val received = mutableListOf<Pair<Surface, Float>>()

        val ok60 = applyPreviewFrameRateHint(
            surface = surface,
            sdkInt = Build.VERSION_CODES.R,
            applyHint = { target, hz -> received += target to hz },
        )
        val ok120 = applyPreviewFrameRateHint(
            surface = surface,
            targetFrameRateHz = PREVIEW_HIGH_TARGET_FRAME_RATE_HZ,
            sdkInt = Build.VERSION_CODES.R,
            applyHint = { target, hz -> received += target to hz },
        )

        assertTrue(ok60)
        assertTrue(ok120)
        assertEquals(listOf(surface to 60f, surface to 120f), received)
        assertEquals(60f, PREVIEW_TARGET_FRAME_RATE_HZ, 0.001f)
        assertEquals(120f, PREVIEW_HIGH_TARGET_FRAME_RATE_HZ, 0.001f)
    }

    @Test
    fun `swallows runtime exception from platform setFrameRate`() {
        val surface = mockk<Surface>()
        every { surface.isValid } returns true

        val ok = applyPreviewFrameRateHint(
            surface = surface,
            sdkInt = Build.VERSION_CODES.TIRAMISU,
            applyHint = { _, _ -> throw IllegalStateException("surface released concurrently") },
        )

        assertFalse(ok)
    }
}
