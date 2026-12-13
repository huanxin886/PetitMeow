package com.aliothmoon.maafw.overlay

import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import org.junit.Assert.assertEquals
import org.junit.Test

class OverlayControllerEffectiveRunModeTest {

    @Test
    fun `accessibility backend resolves overlay mode to foreground even when stored setting lags behind`() {
        assertEquals(
            RunMode.FOREGROUND,
            resolveOverlayEffectiveRunMode(
                requested = RunMode.BACKGROUND,
                backend = RemoteBackend.ACCESSIBILITY,
                foregroundAllowed = true,
            ),
        )
    }

    @Test
    fun `privileged backends follow requested run mode for overlay visibility`() {
        assertEquals(
            RunMode.BACKGROUND,
            resolveOverlayEffectiveRunMode(
                requested = RunMode.BACKGROUND,
                backend = RemoteBackend.SHIZUKU,
                foregroundAllowed = true,
            ),
        )
        assertEquals(
            RunMode.FOREGROUND,
            resolveOverlayEffectiveRunMode(
                requested = RunMode.FOREGROUND,
                backend = RemoteBackend.ROOT,
                foregroundAllowed = true,
            ),
        )
    }
}
