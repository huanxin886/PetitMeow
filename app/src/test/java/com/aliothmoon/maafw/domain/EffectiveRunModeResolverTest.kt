package com.aliothmoon.maafw.domain

import org.junit.Assert.assertEquals
import org.junit.Test

class EffectiveRunModeResolverTest {

    @Test
    fun `accessibility backend always resolves to foreground regardless of requested mode or flag`() {
        assertEquals(
            RunMode.FOREGROUND,
            EffectiveRunModeResolver.resolve(
                requested = RunMode.BACKGROUND,
                backend = RemoteBackend.ACCESSIBILITY,
                foregroundAllowed = true,
            ),
        )
        assertEquals(
            RunMode.FOREGROUND,
            EffectiveRunModeResolver.resolve(
                requested = RunMode.FOREGROUND,
                backend = RemoteBackend.ACCESSIBILITY,
                foregroundAllowed = true,
            ),
        )
        assertEquals(
            RunMode.FOREGROUND,
            EffectiveRunModeResolver.resolve(
                requested = RunMode.BACKGROUND,
                backend = RemoteBackend.ACCESSIBILITY,
                foregroundAllowed = false,
            ),
        )
    }

    @Test
    fun `privileged backends honor requested mode when foreground is allowed`() {
        for (backend in listOf(RemoteBackend.SHIZUKU, RemoteBackend.ROOT)) {
            assertEquals(
                RunMode.FOREGROUND,
                EffectiveRunModeResolver.resolve(RunMode.FOREGROUND, backend, foregroundAllowed = true),
            )
            assertEquals(
                RunMode.BACKGROUND,
                EffectiveRunModeResolver.resolve(RunMode.BACKGROUND, backend, foregroundAllowed = true),
            )
        }
    }

    @Test
    fun `privileged backends fall back to background when foreground is disallowed`() {
        for (backend in listOf(RemoteBackend.SHIZUKU, RemoteBackend.ROOT)) {
            assertEquals(
                RunMode.BACKGROUND,
                EffectiveRunModeResolver.resolve(RunMode.FOREGROUND, backend, foregroundAllowed = false),
            )
            assertEquals(
                RunMode.BACKGROUND,
                EffectiveRunModeResolver.resolve(RunMode.BACKGROUND, backend, foregroundAllowed = false),
            )
        }
    }
}
