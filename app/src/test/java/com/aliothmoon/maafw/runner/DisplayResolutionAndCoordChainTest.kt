package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.calibration.SafeInsetsPx
import com.aliothmoon.maafw.domain.RunMode
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import kotlin.math.abs

class DisplayResolutionAndCoordChainTest {

    // ── 1. 预设保留、自定义 1600×900 与非法输入拦截 ──

    @Test
    fun `内置预设保留 720P 与 1080P，快捷自定义包含 1600x900`() {
        assertEquals(
            listOf("1280x720@240", "1920x1080@280"),
            ResolutionPresets.builtIn.map { it.id },
        )
        assertEquals(ResolutionPresets.builtIn.first(), ResolutionPresets.default)
        assertTrue(
            ResolutionPresets.customQuickFills.any {
                it.resolution.width == 1600 && it.resolution.height == 900
            },
        )
    }

    @Test
    fun `自定义 1600x900、20比9 与同像素不同 DPI 均合法`() {
        val custom1600 = DisplayResolutionValidator.validate(1600, 900, 260)
        assertTrue(custom1600 is DisplayResolutionValidationResult.Valid)

        val ultrawide = DisplayResolutionValidator.validate(2400, 1080, 280)
        assertTrue(ultrawide is DisplayResolutionValidationResult.Valid)

        val dpi240 = DisplayResolutionValidator.validate(1920, 1080, 240)
        val dpi320 = DisplayResolutionValidator.validate(1920, 1080, 320)
        assertTrue(dpi240 is DisplayResolutionValidationResult.Valid)
        assertTrue(dpi320 is DisplayResolutionValidationResult.Valid)
        assertFalse((dpi240 as DisplayResolutionValidationResult.Valid).spec.id == (dpi320 as DisplayResolutionValidationResult.Valid).spec.id)
    }

    @Test
    fun `非法宽高、竖屏、越界 DPI、最大边、缓冲区溢出与内存预算均拒绝且不无声裁剪`() {
        fun assertInvalid(
            w: Int,
            h: Int,
            dpi: Int,
            expected: DisplayResolutionErrorCode,
            limits: DisplayResolutionValidator.Limits = DisplayResolutionValidator.Limits(),
        ) {
            val res = DisplayResolutionValidator.validate(w, h, dpi, limits)
            assertTrue("expected Invalid($expected) for ${w}x${h}@$dpi, got $res", res is DisplayResolutionValidationResult.Invalid)
            assertEquals(expected, (res as DisplayResolutionValidationResult.Invalid).code)
        }

        assertInvalid(0, 720, 240, DisplayResolutionErrorCode.NON_POSITIVE_DIMENSIONS)
        assertInvalid(-1280, 720, 240, DisplayResolutionErrorCode.NON_POSITIVE_DIMENSIONS)
        assertInvalid(1280, 0, 240, DisplayResolutionErrorCode.NON_POSITIVE_DIMENSIONS)
        assertInvalid(720, 1280, 240, DisplayResolutionErrorCode.NOT_LANDSCAPE)
        assertInvalid(1080, 1080, 280, DisplayResolutionErrorCode.NOT_LANDSCAPE)
        assertInvalid(1280, 720, 119, DisplayResolutionErrorCode.DPI_OUT_OF_RANGE)
        assertInvalid(1280, 720, 641, DisplayResolutionErrorCode.DPI_OUT_OF_RANGE)
        assertInvalid(160, 90, 240, DisplayResolutionErrorCode.EDGE_TOO_SMALL)
        assertInvalid(50_000, 30_000, 280, DisplayResolutionErrorCode.BUFFER_MULTIPLICATION_OVERFLOW)
        assertInvalid(Int.MAX_VALUE, 1000, 280, DisplayResolutionErrorCode.BUFFER_MULTIPLICATION_OVERFLOW)
        assertInvalid(5120, 2880, 320, DisplayResolutionErrorCode.EDGE_EXCEEDS_MAX)
        assertInvalid(
            3840,
            2160,
            320,
            DisplayResolutionErrorCode.PIXELS_EXCEED_MAX,
            DisplayResolutionValidator.Limits(maxEdgePx = 4096, maxPixels = 2560L * 1440L),
        )
        assertInvalid(
            1920,
            1080,
            280,
            DisplayResolutionErrorCode.MEMORY_BUDGET_EXCEEDED,
            DisplayResolutionValidator.Limits(memoryBudgetBytes = 32L * 1024 * 1024),
        )
    }

    @Test
    fun `未知分辨率 ID 不得静默视为已成功应用`() {
        val unknown = ResolutionPresets.resolveDetailed("unknown_preset_999")
        assertTrue(unknown is ResolutionLookupResult.UnknownId)
        assertEquals("unknown_preset_999", (unknown as ResolutionLookupResult.UnknownId).requestedId)

        val invalidCustom = ResolutionPresets.resolveDetailed("1920x1080@999")
        assertTrue(invalidCustom is ResolutionLookupResult.UnknownId)

        val customValid = ResolutionPresets.resolveDetailed("1600x900@260")
        assertTrue(customValid is ResolutionLookupResult.CustomValid)
        assertEquals(1600, (customValid as ResolutionLookupResult.CustomValid).preset.resolution.width)

        val blankDefault = ResolutionPresets.resolveDetailed(null)
        assertTrue(blankDefault is ResolutionLookupResult.Defaulted)
    }

    // ── 2. 跟随资源建议 vs 手动固定、所选 vs 上次验证通过 ──

    @Test
    fun `手动固定档位在切换资源模板后绝不被 720P 或 1080P 覆盖`() {
        val custom1600 = ResolutionPreset("自定义 1600×900", DisplayResolution(1600, 900), 260)
        val initial = DisplayResolutionConfigState(
            policy = DisplayResolutionPolicy.MANUAL_FIXED,
            selected = custom1600,
            lastVerified = ResolutionPresets.builtIn[1],
        )

        val afterSwitch720 = DisplayResolutionResolver.onResourceSelected(
            state = initial,
            resourceName = "default",
            resourcePaths = listOf("resource"),
        )
        assertEquals(custom1600, afterSwitch720.state.selected)
        assertEquals(DisplayResolutionPolicy.MANUAL_FIXED, afterSwitch720.state.policy)
        assertNotNull("手动档与资源建议高度不同时应给出兼容性提示而非覆盖", afterSwitch720.compatibilityHint)
    }

    @Test
    fun `跟随资源建议模式随 1080P 与 720P 模板自动切换`() {
        val initial = DisplayResolutionConfigState(
            policy = DisplayResolutionPolicy.FOLLOW_RESOURCE,
            selected = ResolutionPresets.builtIn[0],
        )
        val switched = DisplayResolutionResolver.onResourceSelected(
            state = initial,
            resourceName = "official_1080p",
            resourcePaths = listOf("resource_1080p"),
        )
        assertEquals("1920x1080@280", switched.state.selected.id)
        assertNull(switched.compatibilityHint)
    }

    @Test
    fun `运行中修改只更新所选待生效项，不篡改本轮冻结配置，且支持恢复上次有效配置`() {
        val p720 = ResolutionPresets.builtIn[0]
        val p1080 = ResolutionPresets.builtIn[1]
        val state = DisplayResolutionConfigState(
            policy = DisplayResolutionPolicy.MANUAL_FIXED,
            selected = p1080,
            lastVerified = p720,
            activeForCurrentRun = p1080,
        )

        val planBg = DisplayResolutionResolver.freezeForRun(state, RunMode.BACKGROUND)
        assertTrue(planBg is EffectiveDisplayPlan.BackgroundVirtual)
        val frozen = (planBg as EffectiveDisplayPlan.BackgroundVirtual).frozen
        assertEquals(1920, frozen.width)
        assertEquals(1080, frozen.height)
        assertEquals("manual", frozen.policySource)

        // 运行中改选 720P：待生效 selected 变为 720P，本轮 activeForCurrentRun 保持 1080P
        val updated = state.withSelected(p720)
        assertEquals(p720, updated.selected)
        assertEquals(p1080, updated.activeForCurrentRun)
        assertTrue(updated.hasPendingChangeForNextRun)

        // 恢复上次验证通过配置
        val restored = DisplayResolutionResolver.restoreLastVerified(
            DisplayResolutionConfigState(
                policy = DisplayResolutionPolicy.MANUAL_FIXED,
                selected = ResolutionPreset("自定义", DisplayResolution(1600, 900), 260),
                lastVerified = p1080,
            ),
        )
        assertNotNull(restored)
        assertEquals(p1080, restored!!.selected)

        // 前台模式不走后台虚拟屏自定义档位
        val planFg = DisplayResolutionResolver.freezeForRun(state, RunMode.FOREGROUND)
        assertTrue(planFg is EffectiveDisplayPlan.PrimaryMainScreen)
    }

    // ── 3. 唯一坐标转换链：算例、九点往返 <= 1px、旋转、偏移、张量、预览 ──

    @Test
    fun `文档算例：1920x1080 原生与 1280x720 缓存图，点 (960,432) 映射到原生 (1440,648) 且不二次缩放`() {
        val chain = DisplayCoordinateChain(
            nativeSize = DisplayResolution(1920, 1080),
            cachedImageSize = DisplayResolution(1280, 720),
        )

        val nativePt = chain.cachedToNative(960, 432)
        assertTrue(nativePt is CoordinateMappingResult.Mapped)
        val mapped = nativePt as CoordinateMappingResult.Mapped
        assertEquals(1440, mapped.x)
        assertEquals(648, mapped.y)

        // Maa Click 路径传给框架的是缓存图坐标 (960, 432)，预测落点是原生 (1440, 648)
        val maaDispatch = chain.resolveTouchDispatch(
            input = SpacePoint(CoordinateSpace.CACHED_IMAGE, 960, 432),
            target = TouchDispatchTarget.MAA_CLICK,
            frameDisplayGeneration = 3L,
            activeDisplayGeneration = 3L,
            frameId = 109L,
        )
        assertTrue(maaDispatch is TouchDispatchDecision.Allowed)
        val maaRec = (maaDispatch as TouchDispatchDecision.Allowed).record
        assertEquals(CoordinateSpace.CACHED_IMAGE, maaRec.dispatchedSpace)
        assertEquals(960, maaRec.dispatchedX)
        assertEquals(432, maaRec.dispatchedY)
        assertEquals(1440, maaRec.predictedNativeX)
        assertEquals(648, maaRec.predictedNativeY)

        // 直注原生触控路径发给驱动的是原生 (1440, 648)
        val rawDispatch = chain.resolveTouchDispatch(
            input = SpacePoint(CoordinateSpace.CACHED_IMAGE, 960, 432),
            target = TouchDispatchTarget.DIRECT_NATIVE_INJECT,
            frameDisplayGeneration = 3L,
            activeDisplayGeneration = 3L,
            frameId = 109L,
        )
        assertTrue(rawDispatch is TouchDispatchDecision.Allowed)
        val rawRec = (rawDispatch as TouchDispatchDecision.Allowed).record
        assertEquals(CoordinateSpace.NATIVE_RAW, rawRec.dispatchedSpace)
        assertEquals(1440, rawRec.dispatchedX)
        assertEquals(648, rawRec.dispatchedY)
    }

    @Test
    fun `九点往返映射误差不超过 1 原生像素，覆盖 720P、1080P、1600x900、20比9、窗口偏移与四向旋转`() {
        val scenarios = listOf(
            DisplayCoordinateChain(DisplayResolution(1280, 720), DisplayResolution(1280, 720)),
            DisplayCoordinateChain(DisplayResolution(1920, 1080), DisplayResolution(1280, 720)),
            DisplayCoordinateChain(DisplayResolution(1600, 900), DisplayResolution(1280, 720)),
            DisplayCoordinateChain(DisplayResolution(2400, 1080), DisplayResolution(1600, 720)),
            DisplayCoordinateChain(
                nativeSize = DisplayResolution(1920, 1080),
                cachedImageSize = DisplayResolution(1280, 720),
                windowBounds = WindowBoundsRect(120, 40, 1720, 940),
                safeInsets = SafeInsetsPx(left = 20, top = 10, right = 20, bottom = 10),
            ),
        )

        for (chain in scenarios) {
            val report = chain.verifyNinePointRoundtrip()
            assertTrue(
                "nine-point roundtrip failed for native=${chain.nativeSize} cached=${chain.cachedImageSize}: maxErr=${report.maxErrorNativePx}",
                report.passed && report.maxErrorNativePx <= 1.0,
            )
            assertEquals(9, report.samples.size)
        }

        // 四向旋转可逆性误差为 0
        for (rotation in 0..3) {
            val chain = DisplayCoordinateChain(
                nativeSize = DisplayResolution(1920, 1080),
                cachedImageSize = DisplayResolution(1280, 720),
                rotation = rotation,
            )
            val logicalW = if (rotation % 2 == 0) 1920 else 1080
            val logicalH = if (rotation % 2 == 0) 1080 else 1920
            val pts = listOf(0 to 0, logicalW - 1 to 0, 0 to logicalH - 1, logicalW - 1 to logicalH - 1, logicalW / 2 to logicalH / 2)
            for ((lx, ly) in pts) {
                val nat = chain.logicalToNatural(lx, ly)
                val back = chain.naturalToLogical(nat.first, nat.second)
                assertEquals("rotation=$rotation roundtrip x", lx, back.first)
                assertEquals("rotation=$rotation roundtrip y", ly, back.second)
            }
        }
    }

    @Test
    fun `模型张量 640x384 逆变换还原缓存图与原生坐标，拒绝直接点击与 letterbox 黑边落点`() {
        val chain = DisplayCoordinateChain(
            nativeSize = DisplayResolution(1920, 1080),
            cachedImageSize = DisplayResolution(1280, 720),
        )
        // 1280x720 放入 640x384：scale = min(640/1280, 384/720) = 0.5 -> scaled 640x360, padY = 12
        val spec = TensorLetterboxSpec(tensorWidth = 640, tensorHeight = 384)
        // 黑边区 y=5 必须拒绝
        val padRejected = chain.tensorToCached(320.0, 5.0, spec)
        assertTrue(padRejected is CoordinateMappingResult.Rejected)

        // 中心点 (320, 192) -> cached (640, 360) -> native (960, 540)
        val cached = chain.tensorToCached(320.0, 192.0, spec)
        assertTrue(cached is CoordinateMappingResult.Mapped)
        val c = cached as CoordinateMappingResult.Mapped
        assertTrue(abs(c.x - 640) <= 1)
        assertTrue(abs(c.y - 360) <= 1)

        val back = chain.cachedToTensor(c.x, c.y, spec)
        assertTrue(abs(back.first - 320.0) <= 1.0)
        assertTrue(abs(back.second - 192.0) <= 1.0)

        // 直接把 MODEL_TENSOR 交给触控派发必须拒绝，强制先经逆变换
        val directTensor = chain.resolveTouchDispatch(
            input = SpacePoint(CoordinateSpace.MODEL_TENSOR, 320, 192),
            target = TouchDispatchTarget.DIRECT_NATIVE_INJECT,
            frameDisplayGeneration = 1L,
            activeDisplayGeneration = 1L,
            frameId = 10L,
        )
        assertTrue(directTensor is TouchDispatchDecision.Rejected)
    }

    @Test
    fun `手机预览黑边选点拒绝，画面内往返误差不超过 1 原生像素`() {
        val chain = DisplayCoordinateChain(
            nativeSize = DisplayResolution(1920, 1080),
            cachedImageSize = DisplayResolution(1280, 720),
        )
        // 2400x1080 容器展示 1920x1080：左右各留 240px 黑边
        val outsideLeft = chain.previewToNative(239.5, 540.0, previewWidth = 2400, previewHeight = 1080)
        assertTrue(outsideLeft is CoordinateMappingResult.Rejected)

        val insideStart = chain.previewToNative(240.0, 0.0, previewWidth = 2400, previewHeight = 1080)
        assertTrue(insideStart is CoordinateMappingResult.Mapped)
        assertEquals(0, (insideStart as CoordinateMappingResult.Mapped).x)
        assertEquals(0, insideStart.y)

        val insideCenter = chain.previewToNative(1200.0, 540.0, previewWidth = 2400, previewHeight = 1080)
        assertTrue(insideCenter is CoordinateMappingResult.Mapped)
        assertTrue(abs((insideCenter as CoordinateMappingResult.Mapped).x - 960) <= 1)
        assertTrue(abs(insideCenter.y - 540) <= 1)
    }

    @Test
    fun `重建后旧 displayGeneration 或哨兵 0 派发触控一律作废`() {
        val chain = DisplayCoordinateChain(
            nativeSize = DisplayResolution(1920, 1080),
            cachedImageSize = DisplayResolution(1280, 720),
        )
        val stale = chain.resolveTouchDispatch(
            input = SpacePoint(CoordinateSpace.CACHED_IMAGE, 640, 360),
            target = TouchDispatchTarget.MAA_CLICK,
            frameDisplayGeneration = 2L,
            activeDisplayGeneration = 3L,
            frameId = 50L,
        )
        assertTrue(stale is TouchDispatchDecision.Rejected)
        assertEquals(DisplayErrorCodes.DISPLAY_GENERATION_STALE, (stale as TouchDispatchDecision.Rejected).errorCode)

        val missingGen = chain.resolveTouchDispatch(
            input = SpacePoint(CoordinateSpace.CACHED_IMAGE, 640, 360),
            target = TouchDispatchTarget.MAA_CLICK,
            frameDisplayGeneration = 0L,
            activeDisplayGeneration = 3L,
            frameId = 50L,
        )
        assertTrue(missingGen is TouchDispatchDecision.Rejected)
        assertEquals(DisplayErrorCodes.DISPLAY_GENERATION_STALE, (missingGen as TouchDispatchDecision.Rejected).errorCode)
    }

    // ── 4. display.json schema 与 readyForBusinessInput 门控 ──

    @Test
    fun `display json 输出严格遵循 schemaVersion=1、缺失值写 null 与 ENGINE_NOT_OBSERVABLE，且正确判定 readyForBusinessInput`() {
        // 标准 1080P 全屏无偏移且已验证映射 + 有新帧 -> readyForBusinessInput = true
        val readySnapshot = DisplayDiagnosticsBuilder.build(
            executionId = "r1",
            mode = "background",
            requested = DisplayRequestedSpec(1920, 1080, 280, "manual"),
            displayGeneration = 3L,
            expectedGeneration = 3L,
            display = DisplayActualInfo(id = 2, width = 1920, height = 1080, dpi = 280, rotation = 0),
            window = DisplayWindowInfo(
                displayId = 2,
                targetPackage = "com.miHoYo.Planet",
                targetVisible = true,
                bounds = listOf(0, 0, 1920, 1080),
                source = "task_configuration",
                confidence = "high",
            ),
            capture = DisplayCaptureInfo(width = 1920, height = 1080, frameId = 109L, ageMs = 25L),
            controllerRaw = DisplaySizeInfo(1920, 1080),
            cachedImage = DisplaySizeInfo(1280, 720),
            frameHealth = DisplayFrameHealthInfo(status = "OK", recoveryAttempts = 0, recoveryBudget = 1),
        )
        assertTrue(readySnapshot.touchMapping.verified)
        assertTrue(readySnapshot.readyForBusinessInput)
        assertNull(readySnapshot.engineRenderSize)
        assertEquals("ENGINE_NOT_OBSERVABLE", readySnapshot.unknownReason)

        val jsonStr = DisplayDiagnosticsBuilder.encodeToJson(readySnapshot)
        val parsed = Json.parseToJsonElement(jsonStr).jsonObject
        assertEquals("1", parsed["schemaVersion"]!!.jsonPrimitive.content)
        assertEquals(JsonNull, parsed["engineRenderSize"])
        assertEquals("ENGINE_NOT_OBSERVABLE", parsed["unknownReason"]!!.jsonPrimitive.content)

        // 自定义 1600x900 未经外部触控回显验证时，touchMapping.verified 默认 false -> readyForBusinessInput = false
        val customUnverified = DisplayDiagnosticsBuilder.build(
            executionId = "r2",
            mode = "background",
            requested = DisplayRequestedSpec(1600, 900, 260, "manual"),
            displayGeneration = 4L,
            expectedGeneration = 4L,
            display = DisplayActualInfo(id = 2, width = 1600, height = 900, dpi = 260, rotation = 0),
            window = DisplayWindowInfo(
                displayId = 2,
                targetPackage = "com.miHoYo.Planet",
                targetVisible = true,
                bounds = listOf(0, 0, 1600, 900),
                source = "task_configuration",
                confidence = "high",
            ),
            capture = DisplayCaptureInfo(width = 1600, height = 900, frameId = 12L, ageMs = 15L),
            controllerRaw = DisplaySizeInfo(1600, 900),
            cachedImage = DisplaySizeInfo(1280, 720),
            frameHealth = DisplayFrameHealthInfo(status = "OK", recoveryAttempts = 0, recoveryBudget = 1),
        )
        assertFalse(customUnverified.touchMapping.verified)
        assertFalse(customUnverified.readyForBusinessInput)

        // 后台模式无活跃屏（displayGeneration=0L）与无真实帧（ageMs=-1L）时，JSON 一律输出 null 不写 0
        val inactive = DisplayDiagnosticsBuilder.build(
            executionId = null,
            mode = "background",
            requested = DisplayRequestedSpec(1280, 720, 240, "follow_resource"),
            displayGeneration = 0L,
            expectedGeneration = 1L,
            display = null,
            window = DisplayWindowInfo(
                displayId = null,
                targetPackage = null,
                targetVisible = null,
                bounds = null,
                source = "unavailable",
                confidence = "none",
                unknownReason = "TARGET_WINDOW_BOUNDS_UNOBSERVABLE",
            ),
            capture = DisplayCaptureInfo(width = 1280, height = 720, frameId = 0L, ageMs = null),
            controllerRaw = null,
            cachedImage = null,
            frameHealth = DisplayFrameHealthInfo(status = "CAPTURE_STALE", errorCode = DisplayErrorCodes.CAPTURE_STALE, recoveryAttempts = 0, recoveryBudget = 1),
        )
        assertNull(inactive.displayGeneration)
        assertNull(inactive.capture?.ageMs)
        assertFalse(inactive.readyForBusinessInput)
        val inactiveJson = Json.parseToJsonElement(DisplayDiagnosticsBuilder.encodeToJson(inactive)).jsonObject
        assertEquals(JsonNull, inactiveJson["displayGeneration"])
        assertEquals(JsonNull, inactiveJson["executionId"])
    }
}
