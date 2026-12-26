package com.aliothmoon.maafw.remote.internal

import android.hardware.display.VirtualDisplay
import android.view.Display
import android.view.Surface
import com.aliothmoon.maafw.bridge.NativeBridgeLib
import com.aliothmoon.maafw.constant.VirtualDisplayStatus
import com.aliothmoon.maafw.runner.RemotePreviewPort
import com.aliothmoon.maafw.third.DisplayInfo
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.third.Size
import com.aliothmoon.maafw.third.wrappers.DisplayManager
import com.aliothmoon.maafw.third.wrappers.ServiceManager
import com.aliothmoon.maafw.third.wrappers.WindowManager
import io.mockk.every
import io.mockk.just
import io.mockk.mockk
import io.mockk.mockkStatic
import io.mockk.runs
import io.mockk.unmockkStatic
import io.mockk.verify
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

class VirtualDisplayManagerTest {

    private val trusted = 1 shl 10
    private val ownDisplayGroup = 1 shl 11
    private val alwaysUnlocked = 1 shl 12
    private val ownFocus = 1 shl 14

    @Before
    fun setUp() {
        mockkStatic(Ln::class)
        every { Ln.w(any()) } just runs
    }

    @After
    fun tearDown() = unmockkStatic(Ln::class)

    private fun combined(sdkInt: Int) =
        VirtualDisplayManager.flagTiers(sdkInt).map { tier -> tier.fold(0, Int::or) }

    @Test
    fun `Android 11 to 12 try TRUSTED first and fall back to base-only tier while API 29 stays single tier`() {
        for (sdkInt in listOf(30, 31, 32)) {
            val tiers = combined(sdkInt)
            assertEquals("sdk=$sdkInt should have TRUSTED + base fallback tiers", listOf(trusted, 0), tiers)
            // 遇 SecurityException 时自动回退到 intArrayOf() 兼容档
            val (selectedTier, _) = VirtualDisplayManager.createWithFallback(tiers) { flags ->
                if (flags and trusted != 0) throw SecurityException("ADD_TRUSTED_DISPLAY denied")
                "vd-compat"
            }
            assertEquals(1, selectedTier)
        }
        assertEquals(listOf(0), combined(29))
    }

    @Test
    fun `first tier asks for trusted display and own focus on Android 14+`() {
        val first = combined(34).first()
        assertTrue(first and trusted != 0)
        assertTrue(first and ownFocus != 0)
    }

    @Test
    fun `last tier drops every flag that needs a permission removed in Android 15 QPR2`() {
        for (sdkInt in listOf(30, 31, 32, 33, 34, 35, 36)) {
            val last = combined(sdkInt).last()
            assertFalse(last and trusted != 0)
            assertFalse(last and ownDisplayGroup != 0)
            assertFalse(last and alwaysUnlocked != 0)
        }
    }

    @Test
    fun `Android 14+ retries OWN_DISPLAY_GROUP without TRUSTED before dropping to group 0`() {
        val tiers = combined(35)
        val (selectedTier, _) = VirtualDisplayManager.createWithFallback(tiers) { flags ->
            if (flags and trusted != 0) throw SecurityException("ADD_TRUSTED_DISPLAY denied")
            "vd-own-group"
        }
        assertTrue(tiers[selectedTier] and trusted == 0)
        assertTrue(tiers[selectedTier] and ownDisplayGroup != 0)
    }

    @Test
    fun `first accepted tier wins`() {
        val tried = mutableListOf<Int>()
        val result = VirtualDisplayManager.createWithFallback(listOf(1, 2)) { tried += it; "vd$it" }
        assertEquals(0 to "vd1", result)
        assertEquals(listOf(1), tried)
    }

    @Test
    fun `security exception falls through to the next tier`() {
        val tried = mutableListOf<Int>()
        val result = VirtualDisplayManager.createWithFallback(listOf(1, 2)) {
            tried += it
            if (it == 1) throw SecurityException("Requires ADD_TRUSTED_DISPLAY")
            "vd$it"
        }
        assertEquals(1 to "vd2", result)
        assertEquals(listOf(1, 2), tried)
    }

    @Test(expected = SecurityException::class)
    fun `rejection on the last tier propagates`() {
        VirtualDisplayManager.createWithFallback(listOf(1, 2)) { throw SecurityException("denied") }
    }

    @Test
    fun `effective display flags include baseFlags and display bits without misleading empty brackets`() {
        val flags = (1 shl 2) or (1 shl 7) or (1 shl 8) or (1 shl 9) or (1 shl 10) or (1 shl 11) or (1 shl 12)
        assertEquals(
            "[PRIVATE, TRUSTED, OWN_DISPLAY_GROUP, ALWAYS_UNLOCKED, TOUCH_FEEDBACK_DISABLED, OWN_FOCUS, STEAL_TOP_FOCUS_DISABLED]",
            VirtualDisplayManager.describeDisplayFlags(flags),
        )
        assertEquals("[TOUCH_FEEDBACK_DISABLED]", VirtualDisplayManager.describeDisplayFlags(1 shl 10))
        assertEquals("[]", VirtualDisplayManager.describeDisplayFlags(0))

        // API 30 仅基础位建屏时 Display.flags 为 0，结合 requestedFlags 必须输出 baseFlags 名称而非 []
        val baseOnlyDesc = VirtualDisplayManager.describeDisplayFlags(0, VirtualDisplayManager.baseFlags())
        assertEquals(
            "[PUBLIC, OWN_CONTENT_ONLY, SUPPORTS_TOUCH, DESTROY_CONTENT_ON_REMOVAL]",
            baseOnlyDesc,
        )
        // API 30 拿到 TRUSTED 首档时同时输出 baseFlags 与 TRUSTED
        val api30TrustedDesc = VirtualDisplayManager.describeDisplayFlags(
            flags = 1 shl 7,
            requestedFlags = VirtualDisplayManager.baseFlags() or trusted,
        )
        assertEquals(
            "[PUBLIC, OWN_CONTENT_ONLY, SUPPORTS_TOUCH, DESTROY_CONTENT_ON_REMOVAL, TRUSTED]",
            api30TrustedDesc,
        )
    }

    @Test
    fun `isOwnDisplayGroupMissed only flags group 0 when OWN_DISPLAY_GROUP was requested`() {
        assertTrue(VirtualDisplayManager.isOwnDisplayGroupMissed(ownDisplayGroup, 0))
        assertFalse(VirtualDisplayManager.isOwnDisplayGroupMissed(ownDisplayGroup, 2))
        assertFalse(VirtualDisplayManager.isOwnDisplayGroupMissed(ownDisplayGroup, VirtualDisplayManager.DISPLAY_GROUP_UNKNOWN))
        assertFalse(VirtualDisplayManager.isOwnDisplayGroupMissed(trusted, 0))
    }

    @Test
    fun `other failures do not fall back`() {
        val tried = mutableListOf<Int>()
        val error = runCatching {
            VirtualDisplayManager.createWithFallback(listOf(1, 2)) {
                tried += it
                throw IllegalStateException("surface gone")
            }
        }.exceptionOrNull()
        assertTrue(error is IllegalStateException)
        assertEquals(listOf(1), tried)
    }

    @Test
    fun `displayGeneration 单调递增永不归零，重建后旧代次失效`() {
        val tracker = DisplayGenerationTracker()
        assertEquals(0L, tracker.activeGeneration)
        assertFalse(tracker.isActive(0L))

        val g1 = tracker.activateNext(displayId = 2)
        assertEquals(1L, g1)
        assertTrue(tracker.isActive(g1))
        assertEquals(2, tracker.activeDisplayId)

        // stop 后代次归位非活跃，但全局单调计数不归零
        tracker.deactivate()
        assertEquals(0L, tracker.activeGeneration)
        assertFalse(tracker.isActive(g1))

        val g2 = tracker.activateNext(displayId = 2)
        assertEquals(2L, g2)
        assertFalse("旧代次即使 displayId 相同也必须作废", tracker.isActive(g1))
        assertTrue(tracker.isActive(g2))
    }

    @Test
    fun `后台模式 displayId 非正或实测尺寸与请求不符时拒绝确认，绝不回落主屏`() {
        val requested = VirtualDisplayManager.DisplayConfig(width = 1920, height = 1080, dpi = 280)

        val mainScreen = VirtualDisplayManager.evaluateConfirmation(
            requested = requested,
            displayGeneration = 1L,
            displayId = 0,
            actualWidth = 1920,
            actualHeight = 1080,
            actualDpi = 280,
            rotation = 0,
            flagTier = 0,
            effectiveFlags = 0,
            strictMatch = true,
            imePolicyWarning = null,
        )
        assertFalse(mainScreen.ok)
        assertEquals("DISPLAY_CREATE_FAILED", mainScreen.failureCode)

        val mismatched = VirtualDisplayManager.evaluateConfirmation(
            requested = requested,
            displayGeneration = 2L,
            displayId = 2,
            actualWidth = 1280,
            actualHeight = 720,
            actualDpi = 240,
            rotation = 0,
            flagTier = 0,
            effectiveFlags = 0,
            strictMatch = true,
            imePolicyWarning = null,
        )
        assertFalse(mismatched.ok)
        assertFalse(mismatched.configMatched)
        assertEquals("DISPLAY_CONFIG_MISMATCH", mismatched.failureCode)
        assertEquals(1280, mismatched.actualWidth)
        assertEquals(720, mismatched.actualHeight)
    }

    @Test
    fun `VD-02 非受信任虚拟屏跳过或单次降级警告 IME 策略，不掩盖后续错误`() {
        val warnings = mutableListOf<String>()
        var invoked = 0
        val dedup = java.util.concurrent.atomic.AtomicBoolean(false)

        // API 32 无 TRUSTED flag：按能力跳过，只记一次警告，不调用系统方法
        val skipped1 = VirtualDisplayManager.applyImeHidePolicy(
            sdkInt = 32,
            displayId = 2,
            requestedFlags = 0,
            effectiveDisplayFlags = 0,
            warnedOnce = dedup,
            logWarn = { warnings += it },
            invokeSetHide = { invoked++ },
        )
        val skipped2 = VirtualDisplayManager.applyImeHidePolicy(
            sdkInt = 32,
            displayId = 3,
            requestedFlags = 0,
            effectiveDisplayFlags = 0,
            warnedOnce = dedup,
            logWarn = { warnings += it },
            invokeSetHide = { invoked++ },
        )
        assertEquals(0, invoked)
        assertEquals(VirtualDisplayManager.IME_WARNING_UNTRUSTED_SKIPPED, skipped1.warningCode)
        assertEquals(VirtualDisplayManager.IME_WARNING_UNTRUSTED_SKIPPED, skipped2.warningCode)
        assertEquals("重复触发只记单次警告", 1, warnings.size)

        // 受信任档但系统仍抛 SecurityException：降级为单次警告，不抛异常中断后续建屏核验
        val secWarnings = mutableListOf<String>()
        val secDedup = java.util.concurrent.atomic.AtomicBoolean(false)
        val trustedBit = 1 shl 10
        val displayTrustedBit = 1 shl 7
        val downgraded = VirtualDisplayManager.applyImeHidePolicy(
            sdkInt = 34,
            displayId = 2,
            requestedFlags = trustedBit,
            effectiveDisplayFlags = displayTrustedBit,
            warnedOnce = secDedup,
            logWarn = { secWarnings += it },
            invokeSetHide = {
                throw java.lang.reflect.InvocationTargetException(
                    SecurityException("Attempted to set IME policy to an untrusted virtual display: 2"),
                )
            },
        )
        assertEquals(VirtualDisplayManager.IME_WARNING_UNTRUSTED_SKIPPED, downgraded.warningCode)
        assertEquals(1, secWarnings.size)
        // IME 警告绝不影响正常确认结果，也不会被归类为白屏错误
        val confirmation = VirtualDisplayManager.evaluateConfirmation(
            requested = VirtualDisplayManager.DisplayConfig(1280, 720, 240),
            displayGeneration = 3L,
            displayId = 2,
            actualWidth = 1280,
            actualHeight = 720,
            actualDpi = 240,
            rotation = 0,
            flagTier = 0,
            effectiveFlags = 0,
            strictMatch = true,
            imePolicyWarning = downgraded.warningCode,
        )
        assertTrue(confirmation.ok)
        assertEquals(VirtualDisplayManager.IME_WARNING_UNTRUSTED_SKIPPED, confirmation.imePolicyWarning)
        assertEquals(null, confirmation.failureCode)
    }

    @Test
    fun `运行中屏幕尺寸或旋转角变化时判定需要递增 displayGeneration`() {
        val confirmed = VirtualDisplayManager.evaluateConfirmation(
            requested = VirtualDisplayManager.DisplayConfig(1920, 1080, 280),
            displayGeneration = 3L,
            displayId = 2,
            actualWidth = 1920,
            actualHeight = 1080,
            actualDpi = 280,
            rotation = 0,
            flagTier = 0,
            effectiveFlags = 0,
            strictMatch = true,
            imePolicyWarning = null,
        )
        assertFalse(VirtualDisplayManager.shouldBumpGenerationOnGeometryChange(confirmed, 1920, 1080, 0))
        assertTrue(VirtualDisplayManager.shouldBumpGenerationOnGeometryChange(confirmed, 1920, 1080, 1))
        assertTrue(VirtualDisplayManager.shouldBumpGenerationOnGeometryChange(confirmed, 1280, 720, 0))
    }

    @Test
    fun `resolveRenderFrameRate prefers displayInfo rate and falls back to display refreshRate`() {
        assertEquals(60f, VirtualDisplayManager.resolveRenderFrameRate(60f, 30f), 0.001f)
        assertEquals(90f, VirtualDisplayManager.resolveRenderFrameRate(-1f, 90f), 0.001f)
        assertEquals(120f, VirtualDisplayManager.resolveRenderFrameRate(Float.NaN, 120f), 0.001f)
        assertEquals(-1f, VirtualDisplayManager.resolveRenderFrameRate(0f, -1f), 0.001f)
    }

    @Test
    fun `Android 14+ flagTiers progressively drop DEVICE_DISPLAY_GROUP and OWN_FOCUS before compat fallback`() {
        val deviceDisplayGroup = 1 shl 15
        val stealTopFocusDisabled = 1 shl 16

        val tiers35 = combined(35)
        assertEquals(6, tiers35.size)
        // Tier 0: 全量特权（含 DEVICE_DISPLAY_GROUP + OWN_FOCUS + OWN_DISPLAY_GROUP + ALWAYS_UNLOCKED）
        assertTrue(tiers35[0] and deviceDisplayGroup != 0)
        assertTrue(tiers35[0] and ownFocus != 0)
        assertTrue(tiers35[0] and ownDisplayGroup != 0)
        assertTrue(tiers35[0] and alwaysUnlocked != 0)
        // Tier 1: 先剥离 DEVICE_DISPLAY_GROUP，仍保留 OWN_FOCUS + OWN_DISPLAY_GROUP + ALWAYS_UNLOCKED
        assertFalse(tiers35[1] and deviceDisplayGroup != 0)
        assertTrue(tiers35[1] and ownFocus != 0)
        assertTrue(tiers35[1] and ownDisplayGroup != 0)
        assertTrue(tiers35[1] and alwaysUnlocked != 0)
        // Tier 2: 再剥离 OWN_FOCUS，仍保留 TRUSTED + OWN_DISPLAY_GROUP + ALWAYS_UNLOCKED + STEAL_TOP_FOCUS_DISABLED
        assertFalse(tiers35[2] and deviceDisplayGroup != 0)
        assertFalse(tiers35[2] and ownFocus != 0)
        assertTrue(tiers35[2] and trusted != 0)
        assertTrue(tiers35[2] and ownDisplayGroup != 0)
        assertTrue(tiers35[2] and alwaysUnlocked != 0)
        assertTrue(tiers35[2] and stealTopFocusDisabled != 0)
        // Tier 3: 最小特权独立组（同 API 33 Tier 0）
        assertFalse(tiers35[3] and stealTopFocusDisabled != 0)
        assertTrue(tiers35[3] and ownDisplayGroup != 0)
        assertTrue(tiers35[3] and alwaysUnlocked != 0)
        // Tier 4: 中间独立组档（无 TRUSTED，尝试保留 OWN_DISPLAY_GROUP + ALWAYS_UNLOCKED）
        assertFalse(tiers35[4] and trusted != 0)
        assertTrue(tiers35[4] and ownDisplayGroup != 0)
        assertTrue(tiers35[4] and alwaysUnlocked != 0)
        // Tier 5: 兼容末档（无 TRUSTED / OWN_DISPLAY_GROUP / ALWAYS_UNLOCKED）
        assertFalse(tiers35[5] and trusted != 0)
        assertFalse(tiers35[5] and ownDisplayGroup != 0)
        assertFalse(tiers35[5] and alwaysUnlocked != 0)

        // 模拟仅拒绝 DEVICE_DISPLAY_GROUP 的 ROM：createWithFallback 应停在 Tier 1 而非跌落 compat 末档
        val (selectedTier, _) = VirtualDisplayManager.createWithFallback(tiers35) { flags ->
            if (flags and deviceDisplayGroup != 0) throw SecurityException("CREATE_VIRTUAL_DEVICE denied")
            "vd-ok"
        }
        assertEquals(1, selectedTier)
    }

    @Test
    fun `复用虚拟屏停止出帧时自动释放旧屏与采集 Surface 并递增代次重建，正常出帧时原代次复用`() {
        every { Ln.i(any<String>()) } just runs
        every { Ln.e(any<String>()) } just runs
        every { Ln.e(any<String>(), any()) } just runs

        val wm = mockk<WindowManager>(relaxed = true) {
            every { rotation } returns Surface.ROTATION_0
        }
        val surface1 = mockk<Surface>(relaxed = true)
        val surface2 = mockk<Surface>(relaxed = true)
        val display1 = mockk<Display>(relaxed = true) {
            every { displayId } returns 11
            every { rotation } returns Surface.ROTATION_0
            every { flags } returns 0
            every { refreshRate } returns 60f
        }
        val display2 = mockk<Display>(relaxed = true) {
            every { displayId } returns 12
            every { rotation } returns Surface.ROTATION_0
            every { flags } returns 0
            every { refreshRate } returns 60f
        }
        val vd1 = mockk<VirtualDisplay>(relaxed = true) {
            every { display } returns display1
        }
        val vd2 = mockk<VirtualDisplay>(relaxed = true) {
            every { display } returns display2
        }
        val dm = mockk<DisplayManager>(relaxed = true) {
            every { getDisplayRenderFrameRate(any()) } returns 60f
            every { getDisplayGroupId(any()) } returns 2
            every { getDisplayInfo(11) } returns DisplayInfo(11, Size(1280, 720), Surface.ROTATION_0, 0, 0, 240, "vd-11")
            every { getDisplayInfo(12) } returns DisplayInfo(12, Size(1280, 720), Surface.ROTATION_0, 0, 0, 240, "vd-12")
        }
        var createSeq = 0
        var releaseCapturerCalls = 0
        VirtualDisplayManager.setupCapturer = { _, _ -> if (createSeq == 0) surface1 else surface2 }
        VirtualDisplayManager.releaseCapturer = { releaseCapturerCalls++ }
        VirtualDisplayManager.windowManagerProvider = { wm }
        VirtualDisplayManager.displayManagerProvider = { dm }
        every {
            dm.createNewVirtualDisplayWithDiagnostics(any(), 1280, 720, 240, any(), any(), any())
        } answers {
            val idx = createSeq++
            DisplayManager.VirtualDisplayCreationResult(if (idx == 0) vd1 else vd2, "test", 60f, null)
        }

        var probeAlive = true
        var probeCalls = 0
        VirtualDisplayManager.frameProbe = { _, _, _, _ ->
            probeCalls++
            probeAlive
        }
        try {
            // 1. 首次建屏
            val initial = VirtualDisplayManager.ensureConfiguredDisplay(1280, 720, 240, strictMatch = true)
            assertTrue(initial.ok)
            assertFalse(initial.reused)
            assertEquals(11, initial.displayId)
            assertTrue(initial.displayGeneration > 0L)
            assertTrue(VirtualDisplayManager.stillComposes())
            assertEquals(1, probeCalls)

            // 2. 健康复用：几何匹配且仍在合成出帧 -> 保留原 displayId 与原 displayGeneration
            val reused = VirtualDisplayManager.ensureConfiguredDisplay(1280, 720, 240, strictMatch = true)
            assertTrue(reused.ok)
            assertTrue(reused.reused)
            assertEquals(11, reused.displayId)
            assertEquals(initial.displayGeneration, reused.displayGeneration)
            assertEquals(1, createSeq)
            assertEquals(2, probeCalls)

            // 3. 复用屏停止出帧：自动释放旧 VD 与旧采集 Surface，递增代次重建新屏
            probeAlive = false
            assertFalse(VirtualDisplayManager.stillComposes())
            val rebuilt = VirtualDisplayManager.ensureConfiguredDisplay(1280, 720, 240, strictMatch = true)
            assertTrue(rebuilt.ok)
            assertFalse(rebuilt.reused)
            assertEquals(12, rebuilt.displayId)
            assertTrue(
                "rebuilt displayGeneration (${rebuilt.displayGeneration}) must exceed old (${initial.displayGeneration})",
                rebuilt.displayGeneration > initial.displayGeneration,
            )
            assertFalse(VirtualDisplayManager.isGenerationActive(initial.displayGeneration))
            assertTrue(VirtualDisplayManager.isGenerationActive(rebuilt.displayGeneration))
            verify(exactly = 1) { vd1.release() }
            verify(exactly = 1) { surface1.release() }
            assertEquals(1, releaseCapturerCalls)

            // 4. 停止时释放新 VD 与新采集 Surface
            VirtualDisplayManager.stop()
            verify(exactly = 1) { vd2.release() }
            verify(exactly = 1) { surface2.release() }
            assertEquals(2, releaseCapturerCalls)
            assertFalse(VirtualDisplayManager.stillComposes())
        } finally {
            VirtualDisplayManager.stop()
            VirtualDisplayManager.frameProbe = DisplayFrameProbe::stillComposes
            VirtualDisplayManager.setupCapturer = NativeBridgeLib::setupNativeCapturer
            VirtualDisplayManager.releaseCapturer = NativeBridgeLib::releaseNativeCapturer
            VirtualDisplayManager.windowManagerProvider = { ServiceManager.getWindowManager() }
            VirtualDisplayManager.displayManagerProvider = { ServiceManager.getDisplayManager() }
        }
    }

    @Test
    fun `untrusted or group0 display classification isolates downgraded Huawei VD from trusted own-group VD`() {
        assertTrue(VirtualDisplayManager.hasTrustedFlag(1 shl 7))
        assertFalse(VirtualDisplayManager.hasTrustedFlag(0))

        // 华为 API 31 降档 tier=1, !effTrusted, group=0 -> 命中
        val huaweiInfo = """{"displayId":2,"width":1280,"height":720,"actualWidth":1280,"actualHeight":720,"displayGeneration":1,"flagTier":1,"displayGroupId":0,"effTrusted":false,"effectiveFlags":"[PUBLIC, OWN_CONTENT_ONLY, SUPPORTS_TOUCH]"}"""
        val huaweiCoord = RemotePreviewPort.parseCoordinateSource(huaweiInfo)!!
        assertTrue(huaweiCoord.isUntrustedOrSharedGroup)
        assertEquals(1, huaweiCoord.flagTier)
        assertEquals(0, huaweiCoord.displayGroupId)
        assertEquals(false, huaweiCoord.effTrusted)

        // 仅 effectiveFlags 缺失 TRUSTED 时也能兜底识别为不可信
        val flagsOnlyUntrusted = """{"displayId":3,"width":1280,"height":720,"displayGeneration":1,"effectiveFlags":"[PUBLIC, SUPPORTS_TOUCH]"}"""
        assertTrue(RemotePreviewPort.parseCoordinateSource(flagsOnlyUntrusted)!!.isUntrustedOrSharedGroup)

        // 小米/真我/MuMu 高版本可信独立显示组（tier=0, effTrusted=true, group>0）严格返回 false
        val trustedInfo = """{"displayId":5,"width":1280,"height":720,"actualWidth":1280,"actualHeight":720,"displayGeneration":2,"flagTier":0,"displayGroupId":2,"effTrusted":true,"effectiveFlags":"[PUBLIC, TRUSTED, OWN_DISPLAY_GROUP, ALWAYS_UNLOCKED, OWN_FOCUS]"}"""
        val trustedCoord = RemotePreviewPort.parseCoordinateSource(trustedInfo)!!
        assertFalse(trustedCoord.isUntrustedOrSharedGroup)
        assertEquals(true, trustedCoord.effTrusted)

        // 未建屏（displayId <= 0）绝不误报
        assertFalse(VirtualDisplayStatus(displayId = -1, flagTier = 1, displayGroupId = 0, effTrusted = false).isUntrustedOrSharedGroup)
    }
}
