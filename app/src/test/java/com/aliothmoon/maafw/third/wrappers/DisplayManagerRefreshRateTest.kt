package com.aliothmoon.maafw.third.wrappers

import android.hardware.display.VirtualDisplay
import android.view.Surface
import com.aliothmoon.maafw.constant.AndroidVersions
import com.aliothmoon.maafw.third.Ln
import io.mockk.every
import io.mockk.just
import io.mockk.mockk
import io.mockk.mockkStatic
import io.mockk.runs
import io.mockk.unmockkStatic
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.lang.reflect.InvocationTargetException

class DisplayManagerRefreshRateTest {

    // 真实反射链路测试用的桩类，精确复现 API 34 VirtualDisplayConfig.Builder 签名
    class FakeVirtualDisplayConfig(
        val name: String,
        val width: Int,
        val height: Int,
        val dpi: Int,
        val surface: Surface?,
        val flags: Int,
        val requestedRefreshRate: Float,
    ) {
        class Builder(
            private val name: String,
            private val width: Int,
            private val height: Int,
            private val dpi: Int,
        ) {
            private var surface: Surface? = null
            private var flags: Int = 0
            private var requestedRefreshRate: Float = 0f

            fun setSurface(surface: Surface?): Builder {
                this.surface = surface
                return this
            }

            fun setFlags(flags: Int): Builder {
                this.flags = flags
                return this
            }

            fun setRequestedRefreshRate(refreshRate: Float): Builder {
                this.requestedRefreshRate = refreshRate
                return this
            }

            fun build(): FakeVirtualDisplayConfig =
                FakeVirtualDisplayConfig(name, width, height, dpi, surface, flags, requestedRefreshRate)
        }
    }

    class FakePlatformDisplayManager(
        private val result: VirtualDisplay?,
        private val onCreate: (FakeVirtualDisplayConfig) -> Unit = {},
    ) {
        fun createVirtualDisplay(config: FakeVirtualDisplayConfig): VirtualDisplay? {
            onCreate(config)
            return result
        }
    }

    @Suppress("unused")
    private class DisplayInfoWithField(private val renderFrameRate: Float)

    @Suppress("unused")
    private class DisplayInfoWithMethod(private val rate: Float) {
        fun getRefreshRate(): Float = rate
    }

    @Before
    fun setUp() {
        mockkStatic(Ln::class)
        every { Ln.i(any()) } just runs
        every { Ln.w(any()) } just runs
        every { Ln.e(any()) } just runs
        every { Ln.e(any(), any()) } just runs
    }

    @After
    fun tearDown() {
        DisplayManager.setExperimentalRefreshRateHz(0f)
        unmockkStatic(Ln::class)
    }

    @Test
    fun `API 34+ reflection builds VirtualDisplayConfig with 60Hz requestedRefreshRate`() {
        val surface = mockk<Surface>()
        val expectedVd = mockk<VirtualDisplay>()
        var captured: FakeVirtualDisplayConfig? = null
        val fakeDm = FakePlatformDisplayManager(expectedVd) { captured = it }

        val result = DisplayManager.createVirtualDisplayWithRefreshRateFallback(
            AndroidVersions.API_34_ANDROID_14,
            DisplayManager.VD_REQUESTED_REFRESH_RATE_HZ,
            {
                DisplayManager.createVirtualDisplayViaConfigReflection(
                    fakeDm,
                    FakeVirtualDisplayConfig::class.java.name,
                    FakeVirtualDisplayConfig.Builder::class.java.name,
                    "MaaFwVirtualDisplay",
                    1280,
                    720,
                    240,
                    surface,
                    0x1234,
                    DisplayManager.VD_REQUESTED_REFRESH_RATE_HZ,
                )
            },
            { error("legacy path should not be called when config builder succeeds") },
        )

        assertSame(expectedVd, result.virtualDisplay)
        assertEquals(DisplayManager.VD_CREATE_PATH_CONFIG_BUILDER_60HZ, result.creationPath)
        assertEquals(60f, result.requestedRefreshRate, 0.001f)
        assertNull(result.fallbackReason)

        val config = captured
        assertNotNull(config)
        assertEquals("MaaFwVirtualDisplay", config!!.name)
        assertEquals(1280, config.width)
        assertEquals(720, config.height)
        assertEquals(240, config.dpi)
        assertSame(surface, config.surface)
        assertEquals(0x1234, config.flags)
        assertEquals(60f, config.requestedRefreshRate, 0.001f)
    }

    @Test
    fun `API 34+ falls back safely to legacy 6-arg path on LinkageError ReflectiveOperation Security and Runtime errors`() {
        val failures: List<Throwable> = listOf(
            NoSuchMethodError("setRequestedRefreshRate"),
            ClassNotFoundException("android.hardware.display.VirtualDisplayConfig"),
            NoSuchMethodException("createVirtualDisplay"),
            SecurityException("config path denied"),
            InvocationTargetException(SecurityException("wrapped security denied")),
            IllegalArgumentException("unsupported refresh rate"),
        )

        for (failure in failures) {
            val legacyVd = mockk<VirtualDisplay>()
            var legacyCalls = 0
            val result = DisplayManager.createVirtualDisplayWithRefreshRateFallback(
                AndroidVersions.API_35_ANDROID_15,
                DisplayManager.VD_REQUESTED_REFRESH_RATE_HZ,
                { throw failure },
                {
                    legacyCalls++
                    legacyVd
                },
            )

            assertEquals("legacy fallback must run once for $failure", 1, legacyCalls)
            assertSame(legacyVd, result.virtualDisplay)
            assertEquals(DisplayManager.VD_CREATE_PATH_LEGACY_6ARG_FALLBACK, result.creationPath)
            assertEquals(0f, result.requestedRefreshRate, 0.001f)
            assertNotNull("fallbackReason should explain failure $failure", result.fallbackReason)
        }
    }

    @Test
    fun `API below 34 skips config builder and uses legacy 6-arg path directly`() {
        val legacyVd = mockk<VirtualDisplay>()
        var configCalls = 0
        var legacyCalls = 0

        val result = DisplayManager.createVirtualDisplayWithRefreshRateFallback(
            AndroidVersions.API_33_ANDROID_13,
            DisplayManager.VD_REQUESTED_REFRESH_RATE_HZ,
            {
                configCalls++
                mockk()
            },
            {
                legacyCalls++
                legacyVd
            },
        )

        assertEquals(0, configCalls)
        assertEquals(1, legacyCalls)
        assertSame(legacyVd, result.virtualDisplay)
        assertEquals(DisplayManager.VD_CREATE_PATH_LEGACY_6ARG_FALLBACK, result.creationPath)
        assertEquals(0f, result.requestedRefreshRate, 0.001f)
        assertEquals("api_below_34", result.fallbackReason)
    }

    @Test
    fun `SecurityException from legacy fallback propagates so flagTier downgrade still works`() {
        val thrown = runCatching {
            DisplayManager.createVirtualDisplayWithRefreshRateFallback(
                AndroidVersions.API_35_ANDROID_15,
                DisplayManager.VD_REQUESTED_REFRESH_RATE_HZ,
                { throw InvocationTargetException(SecurityException("Requires ADD_TRUSTED_DISPLAY")) },
                { throw SecurityException("Requires ADD_TRUSTED_DISPLAY") },
            )
        }.exceptionOrNull()

        assertTrue("SecurityException must propagate for tier fallback", thrown is SecurityException)
    }

    @Test
    fun `extractRenderFrameRate reads field falls back to getter and ignores invalid values`() {
        assertEquals(60f, DisplayManager.extractRenderFrameRate(DisplayInfoWithField(60f)), 0.001f)
        assertEquals(120f, DisplayManager.extractRenderFrameRate(DisplayInfoWithMethod(120f)), 0.001f)
        assertEquals(-1f, DisplayManager.extractRenderFrameRate(DisplayInfoWithField(0f)), 0.001f)
        assertEquals(-1f, DisplayManager.extractRenderFrameRate(DisplayInfoWithField(Float.NaN)), 0.001f)
        assertEquals(-1f, DisplayManager.extractRenderFrameRate(null), 0.001f)
    }

    @Test
    fun `120Hz config builder downgrade to 60Hz reports honest 60Hz creationPath requestedRefreshRate and fallbackReason`() {
        val vd60 = mockk<VirtualDisplay>()
        var legacyCalled = 0

        val result = DisplayManager.createVirtualDisplayWithRefreshRateFallback(
            AndroidVersions.API_35_ANDROID_15,
            120f,
            { throw IllegalArgumentException("120Hz unsupported") },
            { vd60 },
            {
                legacyCalled++
                mockk()
            },
        )

        assertSame(vd60, result.virtualDisplay)
        assertEquals(0, legacyCalled)
        assertEquals(DisplayManager.VD_CREATE_PATH_CONFIG_BUILDER_60HZ, result.creationPath)
        assertEquals(60f, result.requestedRefreshRate, 0.001f)
        assertNotNull(result.fallbackReason)
        assertTrue(result.fallbackReason!!.startsWith("downgraded_from_120hz:"))
    }

    @Test
    fun `experimental refresh rate hook defaults strictly to 60Hz and safely supports 30Hz override with 60Hz fallback`() {
        assertEquals(60f, DisplayManager.VD_REQUESTED_REFRESH_RATE_HZ, 0.001f)
        assertEquals(0f, DisplayManager.getExperimentalRefreshRateHz(), 0.001f)
        assertEquals(60f, DisplayManager.resolveRequestedRefreshRate(120f, false), 0.001f)
        assertEquals(120f, DisplayManager.resolveRequestedRefreshRate(120f, true), 0.001f)

        // 非法或越界实验值必须忽略并回退默认 60Hz
        DisplayManager.setExperimentalRefreshRateHz(Float.NaN)
        assertEquals(0f, DisplayManager.getExperimentalRefreshRateHz(), 0.001f)
        assertEquals(60f, DisplayManager.resolveRequestedRefreshRate(60f, false), 0.001f)
        DisplayManager.setExperimentalRefreshRateHz(5f)
        assertEquals(0f, DisplayManager.getExperimentalRefreshRateHz(), 0.001f)
        DisplayManager.setExperimentalRefreshRateHz(240f)
        assertEquals(0f, DisplayManager.getExperimentalRefreshRateHz(), 0.001f)

        // 显式指定 30Hz 实验钩子生效
        DisplayManager.setExperimentalRefreshRateHz(30f)
        assertEquals(30f, DisplayManager.getExperimentalRefreshRateHz(), 0.001f)
        assertEquals(30f, DisplayManager.resolveRequestedRefreshRate(120f, false), 0.001f)

        val vd30 = mockk<VirtualDisplay>()
        val ok30 = DisplayManager.createVirtualDisplayWithRefreshRateFallback(
            AndroidVersions.API_35_ANDROID_15,
            30f,
            { vd30 },
            { error("60Hz fallback not needed when 30Hz succeeds") },
            { error("legacy fallback not needed when 30Hz succeeds") },
        )
        assertSame(vd30, ok30.virtualDisplay)
        assertEquals("config_builder_30hz", ok30.creationPath)
        assertEquals(30f, ok30.requestedRefreshRate, 0.001f)
        assertNull(ok30.fallbackReason)

        // 若 ROM 拒绝 30Hz，自动降级回 60Hz ConfigBuilder 而非退化到旧 6 参接口
        val vd60 = mockk<VirtualDisplay>()
        val fallback = DisplayManager.createVirtualDisplayWithRefreshRateFallback(
            AndroidVersions.API_35_ANDROID_15,
            30f,
            { throw IllegalArgumentException("30Hz unsupported") },
            { vd60 },
            { error("legacy fallback should not be called when 60Hz succeeds") },
        )
        assertSame(vd60, fallback.virtualDisplay)
        assertEquals(DisplayManager.VD_CREATE_PATH_CONFIG_BUILDER_60HZ, fallback.creationPath)
        assertEquals(60f, fallback.requestedRefreshRate, 0.001f)
        assertTrue(fallback.fallbackReason!!.startsWith("downgraded_from_30hz:"))

        // 清除覆盖后恢复默认 60Hz
        DisplayManager.setExperimentalRefreshRateHz(0f)
        assertEquals(60f, DisplayManager.resolveRequestedRefreshRate(60f, false), 0.001f)
    }
}
