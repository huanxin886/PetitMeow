package com.aliothmoon.maafw.runner

import android.graphics.Insets
import android.view.DisplayCutout
import android.view.WindowInsets
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkStatic
import io.mockk.unmockkStatic
import io.mockk.verify
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

class PetitAgentEnvTest {

    @get:Rule
    val temp = TemporaryFolder()

    @Test
    fun `竖屏读取顶部挖孔时自动旋转为横屏左侧安全区且不压缩横屏高度`() {
        val portraitCutout = PetitAgentEnv.normalizeCutoutForLandscape(
            rawLeft = 0,
            rawTop = 110,
            rawRight = 0,
            rawBottom = 0,
            boundsWidth = 1264,
            boundsHeight = 2780,
        )
        assertEquals(PetitAgentEnv.SafeInsets(left = 110, top = 0, right = 0, bottom = 0, refShortSide = 1264), portraitCutout)
        assertEquals("110,0,0,0", portraitCutout.format())
    }

    @Test
    fun `横屏读取挖孔保留左右真实方向并记录短边参考高度`() {
        val leftCutout = PetitAgentEnv.normalizeCutoutForLandscape(
            rawLeft = 96,
            rawTop = 0,
            rawRight = 0,
            rawBottom = 0,
            boundsWidth = 2780,
            boundsHeight = 1264,
        )
        assertEquals(PetitAgentEnv.SafeInsets(left = 96, top = 0, right = 0, bottom = 0, refShortSide = 1264), leftCutout)

        val rightCutout = PetitAgentEnv.normalizeCutoutForLandscape(
            rawLeft = 0,
            rawTop = 0,
            rawRight = 96,
            rawBottom = 0,
            boundsWidth = 2780,
            boundsHeight = 1264,
        )
        assertEquals(PetitAgentEnv.SafeInsets(left = 0, top = 0, right = 96, bottom = 0, refShortSide = 1264), rightCutout)
    }

    @Test
    fun `物理主屏安全区按截屏帧短边等比缩放避免720p双重偏移`() {
        val physical1264 = PetitAgentEnv.SafeInsets(left = 110, top = 0, right = 0, bottom = 0, refShortSide = 1264)

        assertEquals(
            PetitAgentEnv.SafeInsets(left = 63, top = 0, right = 0, bottom = 0, refShortSide = 720),
            physical1264.scaleToFrameHeight(720),
        )
        assertEquals(
            PetitAgentEnv.SafeInsets(left = 94, top = 0, right = 0, bottom = 0, refShortSide = 1080),
            physical1264.scaleToFrameHeight(1080),
        )
        assertEquals(physical1264, physical1264.scaleToFrameHeight(1264))

        // 未指定参考短边（refShortSide=0）保持向后兼容，原样返回
        val legacy = PetitAgentEnv.SafeInsets(left = 80, top = 0, right = 0, bottom = 0)
        assertEquals(legacy, legacy.scaleToFrameHeight(720))
    }

    @Test
    fun `环境变量构造在虚拟屏归零且前台带参考短边时透传PETIT_SAFE_INSETS_REF_SHORT_SIDE`() {
        val piRoot = temp.newFolder("pi")
        val cutout = PetitAgentEnv.SafeInsets(left = 110, top = 0, right = 0, bottom = 0, refShortSide = 1264)

        val virtualEnv = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = cutout,
        )
        assertEquals(4, virtualEnv.size)
        assertEquals("virtual", virtualEnv[PetitAgentEnv.KEY_DISPLAY_MODE])
        assertEquals("0,0,0,0", virtualEnv[PetitAgentEnv.KEY_SAFE_INSETS])
        assertFalse(virtualEnv.containsKey(PetitAgentEnv.KEY_SAFE_INSETS_REF_SHORT_SIDE))
        assertEquals(File(piRoot, "overrides").absolutePath, virtualEnv[PetitAgentEnv.KEY_OVERRIDES_DIR])

        val foregroundEnv = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.FOREGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = cutout,
        )
        assertEquals(5, foregroundEnv.size)
        assertEquals("foreground", foregroundEnv[PetitAgentEnv.KEY_DISPLAY_MODE])
        assertEquals("110,0,0,0", foregroundEnv[PetitAgentEnv.KEY_SAFE_INSETS])
        assertEquals("1264", foregroundEnv[PetitAgentEnv.KEY_SAFE_INSETS_REF_SHORT_SIDE])

        val a11yEnv = PetitAgentEnv.build(
            backend = RemoteBackend.ACCESSIBILITY,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = cutout,
        )
        assertEquals("accessibility", a11yEnv[PetitAgentEnv.KEY_BACKEND_MODE])
        assertEquals("foreground", a11yEnv[PetitAgentEnv.KEY_DISPLAY_MODE])
        assertEquals("110,0,0,0", a11yEnv[PetitAgentEnv.KEY_SAFE_INSETS])
        assertEquals("1264", a11yEnv[PetitAgentEnv.KEY_SAFE_INSETS_REF_SHORT_SIDE])
    }

    @Test
    fun `extractForegroundCutoutInsets仅读取displayCutout绝不并入systemGestures或navigationBars`() {
        mockkStatic(WindowInsets.Type::class)
        try {
            val cutoutMask = 1 shl 7
            val navMask = 1 shl 1
            val gestureMask = 1 shl 4
            every { WindowInsets.Type.displayCutout() } returns cutoutMask
            every { WindowInsets.Type.navigationBars() } returns navMask
            every { WindowInsets.Type.systemGestures() } returns gestureMask

            val cutoutAndroidInsets = mockk<Insets>(relaxed = true)
            val displayCutout = mockk<DisplayCutout> {
                every { safeInsetLeft } returns 0
                every { safeInsetTop } returns 110
                every { safeInsetRight } returns 0
                every { safeInsetBottom } returns 0
            }
            val windowInsets = mockk<WindowInsets> {
                every { getInsetsIgnoringVisibility(cutoutMask) } returns cutoutAndroidInsets
                every { getDisplayCutout() } returns displayCutout
            }

            // 模拟竖屏 1264x2780 读取：应只读 displayCutout 并旋转到横屏 left=110, top=0, right=0, bottom=0
            val result = PetitAgentEnv.extractForegroundCutoutInsets(
                windowInsets = windowInsets,
                boundsWidth = 1264,
                boundsHeight = 2780,
            )
            assertEquals(PetitAgentEnv.SafeInsets(left = 110, top = 0, right = 0, bottom = 0, refShortSide = 1264), result)
            verify(exactly = 1) { windowInsets.getInsetsIgnoringVisibility(cutoutMask) }
            verify(exactly = 0) { WindowInsets.Type.navigationBars() }
            verify(exactly = 0) { WindowInsets.Type.systemGestures() }
        } finally {
            unmockkStatic(WindowInsets.Type::class)
        }
    }
}
