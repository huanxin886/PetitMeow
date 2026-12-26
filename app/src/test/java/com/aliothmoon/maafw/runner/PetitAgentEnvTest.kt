package com.aliothmoon.maafw.runner

import android.content.Context
import android.content.res.Resources
import android.graphics.Insets
import android.util.DisplayMetrics
import android.view.DisplayCutout
import android.view.Surface
import android.view.WindowInsets
import com.aliothmoon.maafw.domain.AgentDefinition
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.settings.AppSettings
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
        assertEquals(5, virtualEnv.size)
        assertEquals("virtual", virtualEnv[PetitAgentEnv.KEY_DISPLAY_MODE])
        assertEquals("0,0,0,0", virtualEnv[PetitAgentEnv.KEY_SAFE_INSETS])
        assertFalse(virtualEnv.containsKey(PetitAgentEnv.KEY_SAFE_INSETS_REF_SHORT_SIDE))
        assertEquals(File(piRoot, "overrides").absolutePath, virtualEnv[PetitAgentEnv.KEY_OVERRIDES_DIR])
        assertEquals(File(piRoot, "runtime/ort_opt_cache").absolutePath, virtualEnv[PetitAgentEnv.KEY_ORT_CACHE_DIR])

        val foregroundEnv = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.FOREGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = cutout,
        )
        assertEquals(6, foregroundEnv.size)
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

    @Test
    fun `环境变量构造按displayDpi有效性透传PETIT_DISPLAY_DPI并支持读取前台densityDpi`() {
        val piRoot = temp.newFolder("pi_dpi")
        val cutout = PetitAgentEnv.SafeInsets(left = 96, top = 0, right = 0, bottom = 0, refShortSide = 1264)

        val env720 = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = cutout,
            displayDpi = 240,
        )
        assertEquals("240", env720[PetitAgentEnv.KEY_DISPLAY_DPI])

        val env1080 = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = cutout,
            displayDpi = 280,
        )
        assertEquals("280", env1080[PetitAgentEnv.KEY_DISPLAY_DPI])

        // 非法或未提供 DPI 时不注入，交由 C++ 按帧高兜底
        val envInvalidLow = PetitAgentEnv.build(
            backend = RemoteBackend.ACCESSIBILITY,
            runMode = RunMode.FOREGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = cutout,
            displayDpi = 40,
        )
        assertFalse(envInvalidLow.containsKey(PetitAgentEnv.KEY_DISPLAY_DPI))

        val envInvalidHigh = PetitAgentEnv.build(
            backend = RemoteBackend.ACCESSIBILITY,
            runMode = RunMode.FOREGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = cutout,
            displayDpi = 2000,
        )
        assertFalse(envInvalidHigh.containsKey(PetitAgentEnv.KEY_DISPLAY_DPI))

        // resolveEffectivePiEnv 正确向 agent 透传 displayDpi
        val plan = RunPlan(
            projectName = "demo",
            projectVersion = "1",
            controller = ControllerDefinition(),
            resource = ResourceDefinition("官服", listOf("./base")),
            runConfigurationId = RunConfigurationId("c1"),
            tasks = listOf(RuntimeTask("钓鱼", "Fishing", emptyList())),
            agents = listOf(AgentDefinition(childExec = "agent", childArgs = emptyList())),
            piEnv = emptyMap(),
        )
        val effectiveEnv = resolveEffectivePiEnv(
            plan = plan,
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            localPiRoot = piRoot,
            effectivePiRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
            displayDpi = 280,
        )
        assertEquals("280", effectiveEnv[PetitAgentEnv.KEY_DISPLAY_DPI])

        // readForegroundDisplayDpi 从 Context.resources.displayMetrics 读取真实 densityDpi
        val metrics = DisplayMetrics().apply { densityDpi = 440 }
        val res = mockk<Resources> { every { displayMetrics } returns metrics }
        val ctx = mockk<Context> { every { resources } returns res }
        assertEquals(440, PetitAgentEnv.readForegroundDisplayDpi(ctx))
    }

    @Test
    fun `环境变量构造按displayShortSide有效性透传PETIT_DISPLAY_SHORT_SIDE并支持读取前台物理短边`() {
        val piRoot = temp.newFolder("pi_short_side")
        val cutout = PetitAgentEnv.SafeInsets.ZERO

        // 1920x1080@280dpi -> 同时透传 PETIT_DISPLAY_DPI=280 与 PETIT_DISPLAY_SHORT_SIDE=1080
        val env1080 = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = cutout,
            displayDpi = 280,
            displayShortSide = 1080,
        )
        assertEquals("280", env1080[PetitAgentEnv.KEY_DISPLAY_DPI])
        assertEquals("1080", env1080[PetitAgentEnv.KEY_DISPLAY_SHORT_SIDE])

        // 合法上下界 360 与 4320 均放行
        val envMin = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = cutout,
            displayShortSide = 360,
        )
        assertEquals("360", envMin[PetitAgentEnv.KEY_DISPLAY_SHORT_SIDE])

        val envMax = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = cutout,
            displayShortSide = 4320,
        )
        assertEquals("4320", envMax[PetitAgentEnv.KEY_DISPLAY_SHORT_SIDE])

        // 缺省、过小、过大时均不写入，由 C++ 安全回退 frame_height
        for (invalid in listOf(null, 0, -720, 359, 4321)) {
            val envInvalid = PetitAgentEnv.build(
                backend = RemoteBackend.ACCESSIBILITY,
                runMode = RunMode.FOREGROUND,
                piRoot = piRoot,
                foregroundSafeInsets = cutout,
                displayShortSide = invalid,
            )
            assertFalse(
                "invalid shortSide=$invalid must not inject PETIT_DISPLAY_SHORT_SIDE",
                envInvalid.containsKey(PetitAgentEnv.KEY_DISPLAY_SHORT_SIDE),
            )
        }

        // resolveEffectivePiEnv 同步透传 displayDpi 与 displayShortSide
        val plan = RunPlan(
            projectName = "demo",
            projectVersion = "1",
            controller = ControllerDefinition(),
            resource = ResourceDefinition("官服", listOf("./base")),
            runConfigurationId = RunConfigurationId("c1"),
            tasks = listOf(RuntimeTask("钓鱼", "Fishing", emptyList())),
            agents = listOf(AgentDefinition(childExec = "agent", childArgs = emptyList())),
            piEnv = emptyMap(),
        )
        val effectiveEnv = resolveEffectivePiEnv(
            plan = plan,
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            localPiRoot = piRoot,
            effectivePiRoot = piRoot,
            foregroundSafeInsets = cutout,
            displayDpi = 280,
            displayShortSide = 1080,
        )
        assertEquals("280", effectiveEnv[PetitAgentEnv.KEY_DISPLAY_DPI])
        assertEquals("1080", effectiveEnv[PetitAgentEnv.KEY_DISPLAY_SHORT_SIDE])

        // readForegroundDisplayShortSide 横/竖屏均取 min(widthPx, heightPx)
        val landscapeMetrics = DisplayMetrics().apply {
            widthPixels = 2400
            heightPixels = 1080
        }
        val landscapeCtx = mockk<Context> {
            every { getSystemService(Context.WINDOW_SERVICE) } returns null
            every { resources } returns mockk { every { displayMetrics } returns landscapeMetrics }
        }
        assertEquals(1080, PetitAgentEnv.readForegroundDisplayShortSide(landscapeCtx))

        val portraitMetrics = DisplayMetrics().apply {
            widthPixels = 1264
            heightPixels = 2780
        }
        val portraitCtx = mockk<Context> {
            every { getSystemService(Context.WINDOW_SERVICE) } returns null
            every { resources } returns mockk { every { displayMetrics } returns portraitMetrics }
        }
        assertEquals(1264, PetitAgentEnv.readForegroundDisplayShortSide(portraitCtx))
    }

    @Test
    fun `默认推理后端为auto且支持三档切换并归整历史nnapi与xnnpack配置`() {
        val piRoot = temp.newFolder("pi_ep_compat")
        val defaultEp = InferenceEp.fromWire(AppSettings().aiInferenceEp)
        assertEquals(InferenceEp.AUTO, defaultEp)
        assertEquals(listOf(InferenceEp.AUTO, InferenceEp.NCNN, InferenceEp.CPU), InferenceEp.SELECTABLE_OPTIONS)

        for (autoRaw in listOf("auto", "AUTO", "nnapi", "NNAPI", "xnnpack", "XNNPACK", "", "unknown")) {
            val resolved = InferenceEp.fromWire(autoRaw)
            assertEquals("raw '$autoRaw' must map to AUTO", InferenceEp.AUTO, resolved)
            val env = PetitAgentEnv.build(
                backend = RemoteBackend.SHIZUKU,
                runMode = RunMode.BACKGROUND,
                piRoot = piRoot,
                foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
                inferenceEp = resolved,
            )
            assertEquals("auto", env[PetitAgentEnv.KEY_INFERENCE_EP])
        }

        for (ncnnRaw in listOf("ncnn", "NCNN", " Ncnn ")) {
            val resolved = InferenceEp.fromWire(ncnnRaw)
            assertEquals("raw '$ncnnRaw' must map to NCNN", InferenceEp.NCNN, resolved)
            val env = PetitAgentEnv.build(
                backend = RemoteBackend.SHIZUKU,
                runMode = RunMode.BACKGROUND,
                piRoot = piRoot,
                foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
                inferenceEp = resolved,
                aiCpuAffinity = false,
                aiNcnnFp16 = false,
            )
            assertEquals("ncnn", env[PetitAgentEnv.KEY_INFERENCE_EP])
            assertEquals("0", env[PetitAgentEnv.KEY_CPU_AFFINITY])
            assertEquals("0", env[PetitAgentEnv.KEY_NCNN_FP16])
        }

        val cpuEnv = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
            inferenceEp = InferenceEp.fromWire("cpu"),
            aiCpuAffinity = true,
            aiNcnnFp16 = true,
        )
        assertEquals("cpu", cpuEnv[PetitAgentEnv.KEY_INFERENCE_EP])
        assertEquals("1", cpuEnv[PetitAgentEnv.KEY_CPU_AFFINITY])
        assertEquals("1", cpuEnv[PetitAgentEnv.KEY_NCNN_FP16])
    }

    @Test
    fun `竖屏读取顶部挖孔时区分ROTATION_90左侧与ROTATION_270反转横屏右侧安全区`() {
        val rot90 = PetitAgentEnv.normalizeCutoutForLandscape(
            rawLeft = 12,
            rawTop = 110,
            rawRight = 0,
            rawBottom = 24,
            boundsWidth = 1264,
            boundsHeight = 2780,
            displayRotation = Surface.ROTATION_90,
        )
        assertEquals(
            PetitAgentEnv.SafeInsets(left = 110, top = 0, right = 24, bottom = 12, refShortSide = 1264),
            rot90,
        )

        val rot270 = PetitAgentEnv.normalizeCutoutForLandscape(
            rawLeft = 12,
            rawTop = 110,
            rawRight = 0,
            rawBottom = 24,
            boundsWidth = 1264,
            boundsHeight = 2780,
            displayRotation = Surface.ROTATION_270,
        )
        assertEquals(
            PetitAgentEnv.SafeInsets(left = 24, top = 12, right = 110, bottom = 0, refShortSide = 1264),
            rot270,
        )
        assertEquals("24,12,110,0", rot270.format())
    }

    @Test
    fun `实景主世界探针超时已放宽至5_5秒以兼容低端机冷启OCR`() {
        assertEquals(
            """[{"PetitStartGame":{"custom_action_param":{"probe_only":true,"timeout_s":5.5,"hud_confirm_frames":1}}}]""",
            SharedTaskQueueExecutor.WORLD_PROBE_OVERRIDE_JSON,
        )
    }

    @Test
    fun `视觉遥测采图环境变量默认严格关闭且仅在显式开启时注入1`() {
        val piRoot = temp.newFolder("pi_vision_telem")
        val defaultEnv = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
        )
        assertFalse(defaultEnv.containsKey(PetitAgentEnv.KEY_VISION_TELEMETRY_CAPTURE))

        val enabledEnv = PetitAgentEnv.build(
            backend = RemoteBackend.SHIZUKU,
            runMode = RunMode.BACKGROUND,
            piRoot = piRoot,
            foregroundSafeInsets = PetitAgentEnv.SafeInsets.ZERO,
            visionTelemetryCaptureEnabled = true,
        )
        assertEquals("1", enabledEnv[PetitAgentEnv.KEY_VISION_TELEMETRY_CAPTURE])
    }
}
