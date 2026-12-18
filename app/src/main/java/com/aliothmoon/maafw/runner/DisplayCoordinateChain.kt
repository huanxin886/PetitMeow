package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.calibration.SafeInsetsPx
import kotlinx.serialization.ExperimentalSerializationApi
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import kotlin.math.hypot
import kotlin.math.min
import kotlin.math.roundToInt

/** 与日志组 / 运行组对齐的显示与帧健康稳定错误码 */
object DisplayErrorCodes {
    const val DISPLAY_CREATE_FAILED = "DISPLAY_CREATE_FAILED"
    const val DISPLAY_GENERATION_STALE = "DISPLAY_GENERATION_STALE"
    const val DISPLAY_CONFIG_MISMATCH = "DISPLAY_CONFIG_MISMATCH"
    const val DISPLAY_TARGET_MISMATCH = "DISPLAY_TARGET_MISMATCH"
    const val CAPTURE_STALE = "CAPTURE_STALE"
    const val FRAME_WHITE_PERSISTENT = "FRAME_WHITE_PERSISTENT"
    const val TOUCH_MAPPING_UNVERIFIED = "TOUCH_MAPPING_UNVERIFIED"
    const val IME_POLICY_UNTRUSTED_SKIPPED = "IME_POLICY_UNTRUSTED_SKIPPED"
    const val ENGINE_NOT_OBSERVABLE = "ENGINE_NOT_OBSERVABLE"
}

/** 窗口矩形：左、上、右、下（右下为开区间 `[left, right) × [top, bottom)`） */
@Serializable
data class WindowBoundsRect(
    val left: Int,
    val top: Int,
    val right: Int,
    val bottom: Int,
) {
    val width: Int get() = right - left
    val height: Int get() = bottom - top

    fun isValid(): Boolean = left >= 0 && top >= 0 && right > left && bottom > top
    fun toList(): List<Int> = listOf(left, top, right, bottom)
}

/** 显式标记坐标所属空间，杜绝混用或二次缩放 */
enum class CoordinateSpace(val wire: String) {
    WINDOW_EFFECTIVE("windowEffective"),
    NATIVE_RAW("native"),
    CACHED_IMAGE("cachedImage"),
    MODEL_TENSOR("modelTensor"),
    PREVIEW_VIEW("preview"),
}

/** 触控下发目标：Maa Click 接收缓存图坐标（由框架缩放一次）；直注接收原生坐标 */
enum class TouchDispatchTarget {
    MAA_CLICK,
    DIRECT_NATIVE_INJECT,
}

data class SpacePoint(
    val space: CoordinateSpace,
    val x: Int,
    val y: Int,
)

sealed interface CoordinateMappingResult {
    data class Mapped(val space: CoordinateSpace, val x: Int, val y: Int) : CoordinateMappingResult
    data class Rejected(val reason: String) : CoordinateMappingResult
}

/** 模型输入张量的 letterbox 与可选源 ROI 参数（例如 640×384） */
data class TensorLetterboxSpec(
    val tensorWidth: Int,
    val tensorHeight: Int,
    val sourceRoi: WindowBoundsRect? = null,
)

/** 每次触控映射的可审计记录：保留输入空间、预测原生落点、最终发给控制器的点及帧代次 */
data class TouchDispatchRecord(
    val inputSpace: CoordinateSpace,
    val inputX: Int,
    val inputY: Int,
    val predictedNativeX: Int,
    val predictedNativeY: Int,
    val dispatchedSpace: CoordinateSpace,
    val dispatchedX: Int,
    val dispatchedY: Int,
    val displayGeneration: Long,
    val frameId: Long,
)

sealed interface TouchDispatchDecision {
    data class Allowed(val record: TouchDispatchRecord) : TouchDispatchDecision
    data class Rejected(val errorCode: String, val reason: String) : TouchDispatchDecision
}

data class NinePointSample(
    val label: String,
    val nativeX: Int,
    val nativeY: Int,
    val cachedX: Int,
    val cachedY: Int,
    val roundtripNativeX: Int,
    val roundtripNativeY: Int,
    val errorNativePx: Double,
)

data class NinePointVerificationReport(
    val passed: Boolean,
    val maxErrorNativePx: Double,
    val samples: List<NinePointSample>,
)

/**
 * 唯一坐标转换链（文档 I 节 §4）：
 * 请求尺寸 / 逻辑屏 <-> 游戏窗口有效区（bounds + insets + 旋转） <-> 原生采集/原生触控
 * <-> Maa 缓存图 <-> 模型张量（逆 letterbox/ROI）/ 手机预览（去黑边反变换）。
 */
class DisplayCoordinateChain(
    val nativeSize: DisplayResolution,
    val cachedImageSize: DisplayResolution,
    val windowBounds: WindowBoundsRect? = null,
    val safeInsets: SafeInsetsPx = SafeInsetsPx(),
    val rotation: Int = 0,
) {
    /** 原生空间内扣除窗口偏移与安全区后的有效内容矩形（右下开区间） */
    val effectiveNativeRect: WindowBoundsRect = computeEffectiveRect()

    private fun computeEffectiveRect(): WindowBoundsRect {
        val nw = nativeSize.width.coerceAtLeast(1)
        val nh = nativeSize.height.coerceAtLeast(1)
        val base = windowBounds?.takeIf { it.isValid() }?.let {
            WindowBoundsRect(
                left = it.left.coerceIn(0, nw - 1),
                top = it.top.coerceIn(0, nh - 1),
                right = it.right.coerceIn(1, nw),
                bottom = it.bottom.coerceIn(1, nh),
            )
        }?.takeIf { it.isValid() } ?: WindowBoundsRect(0, 0, nw, nh)

        val l = (base.left + safeInsets.left.coerceAtLeast(0)).coerceIn(base.left, base.right - 1)
        val t = (base.top + safeInsets.top.coerceAtLeast(0)).coerceIn(base.top, base.bottom - 1)
        val r = (base.right - safeInsets.right.coerceAtLeast(0)).coerceIn(l + 1, base.right)
        val b = (base.bottom - safeInsets.bottom.coerceAtLeast(0)).coerceIn(t + 1, base.bottom)
        return WindowBoundsRect(l, t, r, b)
    }

    /** 缓存图坐标 -> 原生触控/采集坐标（先按有效区比例换算并应用窗口偏移） */
    fun cachedToNative(cx: Int, cy: Int): CoordinateMappingResult {
        if (cachedImageSize.width <= 0 || cachedImageSize.height <= 0 || nativeSize.width <= 0 || nativeSize.height <= 0) {
            return CoordinateMappingResult.Rejected("INVALID_DIMENSIONS")
        }
        if (cx !in 0 until cachedImageSize.width || cy !in 0 until cachedImageSize.height) {
            return CoordinateMappingResult.Rejected("OUTSIDE_CACHED_IMAGE")
        }
        val eff = effectiveNativeRect
        val nx = (eff.left + cx.toDouble() * eff.width / cachedImageSize.width)
            .roundToInt()
            .coerceIn(eff.left, eff.right - 1)
        val ny = (eff.top + cy.toDouble() * eff.height / cachedImageSize.height)
            .roundToInt()
            .coerceIn(eff.top, eff.bottom - 1)
        return CoordinateMappingResult.Mapped(CoordinateSpace.NATIVE_RAW, nx, ny)
    }

    /** 原生触控/采集坐标 -> 缓存图坐标；落在实际有效内容区之外时拒绝 */
    fun nativeToCached(nx: Int, ny: Int): CoordinateMappingResult {
        if (cachedImageSize.width <= 0 || cachedImageSize.height <= 0 || nativeSize.width <= 0 || nativeSize.height <= 0) {
            return CoordinateMappingResult.Rejected("INVALID_DIMENSIONS")
        }
        val eff = effectiveNativeRect
        if (nx !in eff.left until eff.right || ny !in eff.top until eff.bottom) {
            return CoordinateMappingResult.Rejected("OUTSIDE_EFFECTIVE_WINDOW")
        }
        val cx = ((nx - eff.left).toDouble() * cachedImageSize.width / eff.width)
            .roundToInt()
            .coerceIn(0, cachedImageSize.width - 1)
        val cy = ((ny - eff.top).toDouble() * cachedImageSize.height / eff.height)
            .roundToInt()
            .coerceIn(0, cachedImageSize.height - 1)
        return CoordinateMappingResult.Mapped(CoordinateSpace.CACHED_IMAGE, cx, cy)
    }

    /** 有效窗口局部坐标 -> 原生坐标 */
    fun windowEffectiveToNative(wx: Int, wy: Int): CoordinateMappingResult {
        val eff = effectiveNativeRect
        if (wx !in 0 until eff.width || wy !in 0 until eff.height) {
            return CoordinateMappingResult.Rejected("OUTSIDE_WINDOW_EFFECTIVE")
        }
        return CoordinateMappingResult.Mapped(CoordinateSpace.NATIVE_RAW, eff.left + wx, eff.top + wy)
    }

    /** 自然方向坐标 -> 当前旋转角下的逻辑屏坐标（与 TouchCoordMapper.naturalToLogical 同公式） */
    fun naturalToLogical(nx: Int, ny: Int): Pair<Int, Int> {
        val natW = nativeSize.width
        val natH = nativeSize.height
        return when (rotation and 3) {
            1 -> ny to (natW - 1 - nx)
            2 -> (natW - 1 - nx) to (natH - 1 - ny)
            3 -> (natH - 1 - ny) to nx
            else -> nx to ny
        }
    }

    /** 当前旋转角下的逻辑屏坐标 -> 自然方向坐标（严格可逆，误差 0px） */
    fun logicalToNatural(lx: Int, ly: Int): Pair<Int, Int> {
        val natW = nativeSize.width
        val natH = nativeSize.height
        return when (rotation and 3) {
            1 -> (natW - 1 - ly) to lx
            2 -> (natW - 1 - lx) to (natH - 1 - ly)
            3 -> ly to (natH - 1 - lx)
            else -> lx to ly
        }
    }

    /** 模型张量坐标（例如 640×384）-> 逆变换 letterbox 与 ROI 回到缓存图坐标；黑边区拒绝 */
    fun tensorToCached(tx: Double, ty: Double, spec: TensorLetterboxSpec): CoordinateMappingResult {
        if (spec.tensorWidth <= 0 || spec.tensorHeight <= 0 || cachedImageSize.width <= 0 || cachedImageSize.height <= 0) {
            return CoordinateMappingResult.Rejected("INVALID_TENSOR_DIMENSIONS")
        }
        val roi = spec.sourceRoi?.takeIf { it.isValid() }
            ?: WindowBoundsRect(0, 0, cachedImageSize.width, cachedImageSize.height)
        val scale = min(spec.tensorWidth.toDouble() / roi.width, spec.tensorHeight.toDouble() / roi.height)
        val scaledW = roi.width * scale
        val scaledH = roi.height * scale
        val padX = (spec.tensorWidth - scaledW) * 0.5
        val padY = (spec.tensorHeight - scaledH) * 0.5

        if (tx < padX || tx > padX + scaledW || ty < padY || ty > padY + scaledH) {
            return CoordinateMappingResult.Rejected("OUTSIDE_TENSOR_LETTERBOX")
        }
        val cx = (roi.left + (tx - padX) / scale).roundToInt().coerceIn(roi.left, roi.right - 1)
        val cy = (roi.top + (ty - padY) / scale).roundToInt().coerceIn(roi.top, roi.bottom - 1)
        return CoordinateMappingResult.Mapped(CoordinateSpace.CACHED_IMAGE, cx, cy)
    }

    /** 缓存图坐标 -> 模型张量浮点坐标（供往返自检） */
    fun cachedToTensor(cx: Int, cy: Int, spec: TensorLetterboxSpec): Pair<Double, Double> {
        val roi = spec.sourceRoi?.takeIf { it.isValid() }
            ?: WindowBoundsRect(0, 0, cachedImageSize.width, cachedImageSize.height)
        val scale = min(spec.tensorWidth.toDouble() / roi.width, spec.tensorHeight.toDouble() / roi.height)
        val scaledW = roi.width * scale
        val scaledH = roi.height * scale
        val padX = (spec.tensorWidth - scaledW) * 0.5
        val padY = (spec.tensorHeight - scaledH) * 0.5
        return (padX + (cx - roi.left) * scale) to (padY + (cy - roi.top) * scale)
    }

    /**
     * 手机预览控件坐标 -> 去掉留白黑边并反变换为原生坐标。
     * 落在留白黑边或控件外一律拒绝，绝不静默钳成边缘误点。
     */
    fun previewToNative(
        viewX: Double,
        viewY: Double,
        previewWidth: Int,
        previewHeight: Int,
    ): CoordinateMappingResult {
        if (previewWidth <= 0 || previewHeight <= 0 || nativeSize.width <= 0 || nativeSize.height <= 0) {
            return CoordinateMappingResult.Rejected("INVALID_PREVIEW_DIMENSIONS")
        }
        val eff = effectiveNativeRect
        val scale = min(previewWidth.toDouble() / eff.width, previewHeight.toDouble() / eff.height)
        val drawnW = eff.width * scale
        val drawnH = eff.height * scale
        val offsetX = (previewWidth - drawnW) * 0.5
        val offsetY = (previewHeight - drawnH) * 0.5

        if (viewX < offsetX || viewX >= offsetX + drawnW || viewY < offsetY || viewY >= offsetY + drawnH) {
            return CoordinateMappingResult.Rejected("OUTSIDE_PREVIEW_CONTENT")
        }
        val u = (viewX - offsetX) / drawnW
        val v = (viewY - offsetY) / drawnH
        val nx = (eff.left + u * eff.width).roundToInt().coerceIn(eff.left, eff.right - 1)
        val ny = (eff.top + v * eff.height).roundToInt().coerceIn(eff.top, eff.bottom - 1)
        return CoordinateMappingResult.Mapped(CoordinateSpace.NATIVE_RAW, nx, ny)
    }

    /**
     * 统一触控下发门控与空间转换：
     * 1. 先核验 displayGeneration（缺代次 `<=0` 或与当前活跃代次不一致直接拒止）；
     * 2. 拒绝未经逆变换的 MODEL_TENSOR / PREVIEW_VIEW 直接作为点击输入；
     * 3. 按下发目标输出单一路径坐标：MAA_CLICK 交缓存图坐标避免二次缩放，DIRECT_NATIVE_INJECT 交原生坐标。
     */
    fun resolveTouchDispatch(
        input: SpacePoint,
        target: TouchDispatchTarget,
        frameDisplayGeneration: Long,
        activeDisplayGeneration: Long,
        frameId: Long,
    ): TouchDispatchDecision {
        if (frameDisplayGeneration <= 0L || activeDisplayGeneration <= 0L || frameDisplayGeneration != activeDisplayGeneration) {
            return TouchDispatchDecision.Rejected(
                errorCode = DisplayErrorCodes.DISPLAY_GENERATION_STALE,
                reason = "stale or missing displayGeneration: frame=$frameDisplayGeneration active=$activeDisplayGeneration",
            )
        }
        if (input.space == CoordinateSpace.MODEL_TENSOR || input.space == CoordinateSpace.PREVIEW_VIEW) {
            return TouchDispatchDecision.Rejected(
                errorCode = DisplayErrorCodes.TOUCH_MAPPING_UNVERIFIED,
                reason = "${input.space.wire} coordinates cannot be dispatched directly without inverse transform",
            )
        }

        val nativeMapped = when (input.space) {
            CoordinateSpace.CACHED_IMAGE -> cachedToNative(input.x, input.y)
            CoordinateSpace.WINDOW_EFFECTIVE -> windowEffectiveToNative(input.x, input.y)
            CoordinateSpace.NATIVE_RAW -> {
                val eff = effectiveNativeRect
                if (input.x !in eff.left until eff.right || input.y !in eff.top until eff.bottom) {
                    CoordinateMappingResult.Rejected("OUTSIDE_EFFECTIVE_WINDOW")
                } else {
                    CoordinateMappingResult.Mapped(CoordinateSpace.NATIVE_RAW, input.x, input.y)
                }
            }
            CoordinateSpace.MODEL_TENSOR, CoordinateSpace.PREVIEW_VIEW -> unreachable()
        }
        if (nativeMapped is CoordinateMappingResult.Rejected) {
            return TouchDispatchDecision.Rejected(DisplayErrorCodes.TOUCH_MAPPING_UNVERIFIED, nativeMapped.reason)
        }
        val nativePt = nativeMapped as CoordinateMappingResult.Mapped

        val dispatched = when (target) {
            TouchDispatchTarget.DIRECT_NATIVE_INJECT -> nativePt
            TouchDispatchTarget.MAA_CLICK -> {
                if (input.space == CoordinateSpace.CACHED_IMAGE) {
                    CoordinateMappingResult.Mapped(CoordinateSpace.CACHED_IMAGE, input.x, input.y)
                } else {
                    when (val cached = nativeToCached(nativePt.x, nativePt.y)) {
                        is CoordinateMappingResult.Mapped -> cached
                        is CoordinateMappingResult.Rejected ->
                            return TouchDispatchDecision.Rejected(DisplayErrorCodes.TOUCH_MAPPING_UNVERIFIED, cached.reason)
                    }
                }
            }
        }

        return TouchDispatchDecision.Allowed(
            TouchDispatchRecord(
                inputSpace = input.space,
                inputX = input.x,
                inputY = input.y,
                predictedNativeX = nativePt.x,
                predictedNativeY = nativePt.y,
                dispatchedSpace = dispatched.space,
                dispatchedX = dispatched.x,
                dispatchedY = dispatched.y,
                displayGeneration = activeDisplayGeneration,
                frameId = frameId,
            ),
        )
    }

    /** 九宫格九点自动化往返验证：Native -> Cached -> Native 最大误差必须 <= [toleranceNativePx] */
    fun verifyNinePointRoundtrip(toleranceNativePx: Double = 1.0): NinePointVerificationReport {
        val eff = effectiveNativeRect
        val xs = listOf("left" to eff.left, "center" to (eff.left + (eff.width - 1) / 2), "right" to (eff.right - 1))
        val ys = listOf("top" to eff.top, "middle" to (eff.top + (eff.height - 1) / 2), "bottom" to (eff.bottom - 1))
        val samples = mutableListOf<NinePointSample>()
        var maxErr = 0.0
        for ((yName, ny) in ys) {
            for ((xName, nx) in xs) {
                val toCached = nativeToCached(nx, ny) as? CoordinateMappingResult.Mapped
                    ?: return NinePointVerificationReport(false, Double.POSITIVE_INFINITY, samples)
                val backNative = cachedToNative(toCached.x, toCached.y) as? CoordinateMappingResult.Mapped
                    ?: return NinePointVerificationReport(false, Double.POSITIVE_INFINITY, samples)
                val err = hypot((backNative.x - nx).toDouble(), (backNative.y - ny).toDouble())
                if (err > maxErr) maxErr = err
                samples += NinePointSample(
                    label = "${yName}_${xName}",
                    nativeX = nx,
                    nativeY = ny,
                    cachedX = toCached.x,
                    cachedY = toCached.y,
                    roundtripNativeX = backNative.x,
                    roundtripNativeY = backNative.y,
                    errorNativePx = err,
                )
            }
        }
        return NinePointVerificationReport(
            passed = maxErr <= toleranceNativePx,
            maxErrorNativePx = maxErr,
            samples = samples,
        )
    }

    private fun unreachable(): Nothing = error("unreachable coordinate space branch")
}

// ── display.json schema（严格对齐文档 I 节 §4，schemaVersion = 1） ──

@Serializable
data class DisplayRequestedSpec(
    val width: Int,
    val height: Int,
    val dpi: Int,
    val source: String,
)

@Serializable
data class DisplayActualInfo(
    val id: Int,
    val width: Int,
    val height: Int,
    val dpi: Int,
    val rotation: Int,
    val flagTier: Int? = null,
    val flags: String? = null,
)

@Serializable
data class DisplayWindowInfo(
    val displayId: Int?,
    val targetPackage: String? = null,
    val targetVisible: Boolean?,
    val bounds: List<Int>? = null,
    val source: String = "unavailable",
    val confidence: String = "none",
    val unknownReason: String? = null,
    val mismatchReason: String? = null,
)

@Serializable
data class DisplayCaptureInfo(
    val width: Int,
    val height: Int,
    val frameId: Long,
    val ageMs: Long? = null,
    val readCount: Long? = null,
    val lumaMin: Int? = null,
    val lumaMax: Int? = null,
    val lumaMean: Int? = null,
    val solidState: String? = null,
    val contentHash: String? = null,
)

@Serializable
data class DisplaySizeInfo(
    val width: Int,
    val height: Int,
)

@Serializable
data class DisplayTouchMappingInfo(
    val inputSpace: String,
    val scaledBy: String,
    val verified: Boolean,
    val verificationSource: String? = null,
    val maxRoundtripErrorPx: Double? = null,
)

@Serializable
data class DisplayFrameHealthInfo(
    val status: String,
    val errorCode: String? = null,
    val recoveryAttempts: Int = 0,
    val recoveryBudget: Int = 1,
    val imePolicyWarning: String? = null,
)

@Serializable
data class DisplayDiagnosticsSnapshot(
    val schemaVersion: Int = 1,
    val executionId: String? = null,
    val displayGeneration: Long? = null,
    val mode: String,
    val requested: DisplayRequestedSpec,
    val display: DisplayActualInfo? = null,
    val window: DisplayWindowInfo,
    val capture: DisplayCaptureInfo? = null,
    val controllerRaw: DisplaySizeInfo? = null,
    val cachedImage: DisplaySizeInfo? = null,
    val touchMapping: DisplayTouchMappingInfo,
    val frameHealth: DisplayFrameHealthInfo,
    val engineRenderSize: DisplaySizeInfo? = null,
    val unknownReason: String = DisplayErrorCodes.ENGINE_NOT_OBSERVABLE,
    val readyForBusinessInput: Boolean = false,
    val blockingReasons: List<String> = emptyList(),
    // ── 全链路触控 / 帧率 / 保活 / 焦点 / 身份实测遥测（未观测一律为 null 并附原因，绝不伪造） ──
    val creationPath: String? = null,
    val requestedRefreshRate: Double? = null,
    val displayGroupId: Int? = null,
    val renderFrameRate: Double? = null,
    val fpsSource: String? = null,
    val fpsSourceDetail: String? = null,
    val observedFps: Double? = null,
    val keepAliveMode: String? = null,
    val displayAwakeState: String? = null,
    val touchBackend: String? = null,
    val touchInjectDropCount: Long? = null,
    val touchSecurityExceptionCount: Long? = null,
    val touchConsecutiveFailureCount: Int? = null,
    val touchLastRejectionReason: String? = null,
    val touchShellFallbackCount: Long? = null,
    val touchShellFallbackSuccessCount: Long? = null,
    val previewTouchRejectedByLeaseCount: Long? = null,
    val previewTouchLastRejectionReason: String? = null,
    val remoteUid: Int? = null,
    val remoteRole: String? = null,
    val actualDisplaySize: DisplaySizeInfo? = null,
    val actualRotation: Int? = null,
    val geometryMismatchReason: String? = null,
    val focusBoostEnabled: Boolean? = null,
    val focusBoostState: String? = null,
    val telemetryUnknownReasons: Map<String, String> = emptyMap(),
)

/** 统一生成 display.json 与判定 readyForBusinessInput（显示放行门控，不替代 HUD 业务就绪） */
object DisplayDiagnosticsBuilder {

    @OptIn(ExperimentalSerializationApi::class)
    private val wireJson = Json {
        encodeDefaults = true
        explicitNulls = true
        ignoreUnknownKeys = true
    }

    fun encodeToJson(snapshot: DisplayDiagnosticsSnapshot): String = wireJson.encodeToString(snapshot)

    fun decodeFromJson(raw: String): DisplayDiagnosticsSnapshot = wireJson.decodeFromString(raw)

    /** 将系统特权进程 UID 映射为可读角色标识；未知返回 null。 */
    fun remoteRoleForUid(uid: Int?): String? = when (uid) {
        null -> null
        0 -> "root"
        2000 -> "shell"
        else -> "app"
    }

    /** 统一帧率来源口径为 `SF` / `CAP` / `null`（未观测绝不伪造）。 */
    fun normalizeFpsSource(raw: String?): String? = when (raw?.trim()?.lowercase()) {
        "sf", "task_fps" -> "SF"
        "cap", "frame_count" -> "CAP"
        else -> null
    }

    fun build(
        executionId: String?,
        mode: String,
        requested: DisplayRequestedSpec,
        displayGeneration: Long?,
        expectedGeneration: Long? = displayGeneration,
        display: DisplayActualInfo?,
        window: DisplayWindowInfo,
        capture: DisplayCaptureInfo?,
        controllerRaw: DisplaySizeInfo?,
        cachedImage: DisplaySizeInfo?,
        frameHealth: DisplayFrameHealthInfo,
        strictMatchRequested: Boolean = true,
        touchMappingVerifiedOverride: Boolean? = null,
        touchInputSpace: String = CoordinateSpace.CACHED_IMAGE.wire,
        touchScaledBy: String = "MaaFramework",
        creationPath: String? = null,
        requestedRefreshRate: Double? = null,
        displayGroupId: Int? = null,
        renderFrameRate: Double? = null,
        fpsSource: String? = null,
        fpsSourceDetail: String? = null,
        observedFps: Double? = null,
        keepAliveMode: String? = null,
        displayAwakeState: String? = null,
        touchBackend: String? = null,
        touchInjectDropCount: Long? = null,
        touchSecurityExceptionCount: Long? = null,
        touchConsecutiveFailureCount: Int? = null,
        touchLastRejectionReason: String? = null,
        touchShellFallbackCount: Long? = null,
        touchShellFallbackSuccessCount: Long? = null,
        previewTouchRejectedByLeaseCount: Long? = null,
        previewTouchLastRejectionReason: String? = null,
        remoteUid: Int? = null,
        remoteRole: String? = null,
        geometryMismatchReason: String? = null,
        focusBoostEnabled: Boolean? = null,
        focusBoostState: String? = null,
        telemetryUnknownReasons: Map<String, String> = emptyMap(),
    ): DisplayDiagnosticsSnapshot {
        // 缺失或非活跃代次统一归为 null，绝不写 0 冒充有效代次
        val normalizedGen = displayGeneration?.takeIf { it > 0L }
        val normalizedCapture = capture?.let { c ->
            c.copy(ageMs = c.ageMs?.takeIf { it >= 0L })
        }

        val nativeDim = display?.let { DisplayResolution(it.width, it.height) }
            ?: normalizedCapture?.let { DisplayResolution(it.width, it.height) }
        val cachedDim = cachedImage?.let { DisplayResolution(it.width, it.height) } ?: nativeDim
        val windowRect = window.bounds?.takeIf { it.size == 4 }?.let {
            WindowBoundsRect(it[0], it[1], it[2], it[3]).takeIf { r -> r.isValid() }
        }

        val roundtrip = if (nativeDim != null && cachedDim != null) {
            DisplayCoordinateChain(
                nativeSize = nativeDim,
                cachedImageSize = cachedDim,
                windowBounds = windowRect,
                rotation = display?.rotation ?: 0,
            ).verifyNinePointRoundtrip()
        } else {
            null
        }

        // 分层核验门控：
        // 1. 外部回显实测（touchMappingVerifiedOverride）优先；
        // 2. 否则仅内置标准 16:9 预设（720P/1080P）在实测全屏无偏移、无旋转、九点误差<=1px 时自动确认，
        //    自定义分辨率/非 16:9/偏移窗口/未知边界默认 false，防误点。
        val autoPresetEligible = display != null &&
            normalizedCapture != null &&
            display.rotation == 0 &&
            display.width == requested.width &&
            display.height == requested.height &&
            display.width == normalizedCapture.width &&
            display.height == normalizedCapture.height &&
            DisplayResolutionResolver.isStandardBuiltInSize(display.width, display.height) &&
            windowRect == WindowBoundsRect(0, 0, display.width, display.height) &&
            roundtrip?.passed == true

        val mappingVerified = touchMappingVerifiedOverride ?: autoPresetEligible
        val verificationSource = when {
            touchMappingVerifiedOverride == true -> "EXPLICIT_VERIFICATION"
            touchMappingVerifiedOverride == false -> "EXPLICIT_REJECTED"
            // cachedImage 缺失时由 nativeDim 兜底参与九点自检，显式标注回退来源，避免静默报完整缓存图自检
            autoPresetEligible && cachedImage == null -> "PRESET_FULLSCREEN_SELF_CHECK_NATIVE_FALLBACK"
            autoPresetEligible -> "PRESET_FULLSCREEN_SELF_CHECK"
            else -> "UNVERIFIED_CUSTOM_OR_OFFSET"
        }

        val touchMapping = DisplayTouchMappingInfo(
            inputSpace = touchInputSpace,
            scaledBy = touchScaledBy,
            verified = mappingVerified,
            verificationSource = verificationSource,
            maxRoundtripErrorPx = roundtrip?.maxErrorNativePx?.takeIf { it.isFinite() },
        )

        val blockers = mutableListOf<String>()
        val isBackground = mode == "background"
        if (isBackground) {
            if (display == null || display.id <= 0) {
                blockers += DisplayErrorCodes.DISPLAY_CREATE_FAILED
            }
            if (normalizedGen == null || (expectedGeneration != null && expectedGeneration > 0L && normalizedGen != expectedGeneration)) {
                blockers += DisplayErrorCodes.DISPLAY_GENERATION_STALE
            }
            if (display != null && strictMatchRequested &&
                (display.width != requested.width || display.height != requested.height)
            ) {
                blockers += DisplayErrorCodes.DISPLAY_CONFIG_MISMATCH
            }
            if (display != null && normalizedCapture != null &&
                (display.width != normalizedCapture.width || display.height != normalizedCapture.height)
            ) {
                blockers += DisplayErrorCodes.DISPLAY_CONFIG_MISMATCH
            }
            if (controllerRaw != null && normalizedCapture != null &&
                (controllerRaw.width != normalizedCapture.width || controllerRaw.height != normalizedCapture.height)
            ) {
                blockers += DisplayErrorCodes.DISPLAY_CONFIG_MISMATCH
            }
            if (window.displayId == 0 ||
                (display != null && window.displayId != null && window.displayId != display.id) ||
                window.targetVisible == false ||
                !window.mismatchReason.isNullOrBlank()
            ) {
                blockers += DisplayErrorCodes.DISPLAY_TARGET_MISMATCH
            }
        }
        if (normalizedCapture == null || normalizedCapture.frameId <= 0L) {
            blockers += DisplayErrorCodes.CAPTURE_STALE
        }
        when (frameHealth.status) {
            "CAPTURE_STALE" -> blockers += DisplayErrorCodes.CAPTURE_STALE
            "FRAME_WHITE_PERSISTENT" -> blockers += DisplayErrorCodes.FRAME_WHITE_PERSISTENT
            "DISPLAY_TARGET_MISMATCH" -> blockers += DisplayErrorCodes.DISPLAY_TARGET_MISMATCH
        }
        if (!touchMapping.verified) {
            blockers += DisplayErrorCodes.TOUCH_MAPPING_UNVERIFIED
        }

        val distinctBlockers = blockers.distinct()
        val normalizedReqHz = requestedRefreshRate?.takeIf { it.isFinite() && it > 0.0 }
        val normalizedRenderHz = renderFrameRate?.takeIf { it.isFinite() && it > 0.0 }
        val normalizedObservedFps = observedFps?.takeIf { it.isFinite() && it >= 0.0 }
        val normalizedGroupId = displayGroupId?.takeIf { it >= 0 }
        val normalizedFpsSource = normalizeFpsSource(fpsSource)
        val normalizedActualSize = display?.let { DisplaySizeInfo(it.width, it.height) }
        val normalizedActualRot = display?.rotation
        val normalizedRole = remoteRole?.takeIf { it.isNotBlank() } ?: remoteRoleForUid(remoteUid)
        val unknownReasons = linkedMapOf<String, String>().apply {
            putAll(telemetryUnknownReasons)
            if (creationPath.isNullOrBlank()) putIfAbsent("creationPath", "runtime_creation_path_unobserved")
            if (normalizedReqHz == null) putIfAbsent("requestedRefreshRate", "requested_refresh_rate_unobserved")
            if (normalizedGroupId == null) putIfAbsent("displayGroupId", "display_group_id_unobserved")
            if (normalizedRenderHz == null) putIfAbsent("renderFrameRate", "render_frame_rate_unobserved")
            if (normalizedFpsSource == null) putIfAbsent("fpsSource", "fps_monitor_inactive_or_unobserved")
            if (keepAliveMode.isNullOrBlank()) putIfAbsent("keepAliveMode", "keep_alive_mode_unobserved")
            if (displayAwakeState.isNullOrBlank()) putIfAbsent("displayAwakeState", "display_awake_state_unobserved")
            if (touchBackend.isNullOrBlank()) putIfAbsent("touchBackend", "touch_backend_unobserved")
            if (remoteUid == null) putIfAbsent("remoteUid", "remote_uid_unobserved")
            if (normalizedRole == null) putIfAbsent("remoteRole", "remote_role_unobserved")
            if (normalizedActualSize == null) putIfAbsent("actualDisplaySize", "actual_display_size_unobserved")
            if (normalizedActualRot == null) putIfAbsent("actualRotation", "actual_rotation_unobserved")
            if (cachedImage == null) {
                // 08-A: cachedImage 未观测时记录显式回退原因，避免静默以 nativeDim 顶替
                putIfAbsent(
                    "cachedImage",
                    if (nativeDim != null) "cached_image_unobserved_fallback_to_native" else "cached_image_unobserved",
                )
            }
        }

        return DisplayDiagnosticsSnapshot(
            schemaVersion = 1,
            executionId = executionId?.takeIf { it.isNotBlank() },
            displayGeneration = normalizedGen,
            mode = mode,
            requested = requested,
            display = display,
            window = window,
            capture = normalizedCapture,
            controllerRaw = controllerRaw,
            cachedImage = cachedImage,
            touchMapping = touchMapping,
            frameHealth = frameHealth,
            engineRenderSize = null,
            unknownReason = DisplayErrorCodes.ENGINE_NOT_OBSERVABLE,
            readyForBusinessInput = distinctBlockers.isEmpty(),
            blockingReasons = distinctBlockers,
            creationPath = creationPath?.takeIf { it.isNotBlank() },
            requestedRefreshRate = normalizedReqHz,
            displayGroupId = normalizedGroupId,
            renderFrameRate = normalizedRenderHz,
            fpsSource = normalizedFpsSource,
            fpsSourceDetail = fpsSourceDetail?.takeIf { it.isNotBlank() },
            observedFps = normalizedObservedFps,
            keepAliveMode = keepAliveMode?.takeIf { it.isNotBlank() },
            displayAwakeState = displayAwakeState?.takeIf { it.isNotBlank() },
            touchBackend = touchBackend?.takeIf { it.isNotBlank() },
            touchInjectDropCount = touchInjectDropCount,
            touchSecurityExceptionCount = touchSecurityExceptionCount,
            touchConsecutiveFailureCount = touchConsecutiveFailureCount,
            touchLastRejectionReason = touchLastRejectionReason?.takeIf { it.isNotBlank() },
            touchShellFallbackCount = touchShellFallbackCount,
            touchShellFallbackSuccessCount = touchShellFallbackSuccessCount,
            previewTouchRejectedByLeaseCount = previewTouchRejectedByLeaseCount,
            previewTouchLastRejectionReason = previewTouchLastRejectionReason?.takeIf { it.isNotBlank() },
            remoteUid = remoteUid,
            remoteRole = normalizedRole,
            actualDisplaySize = normalizedActualSize,
            actualRotation = normalizedActualRot,
            geometryMismatchReason = geometryMismatchReason?.takeIf { it.isNotBlank() },
            focusBoostEnabled = focusBoostEnabled,
            focusBoostState = focusBoostState?.takeIf { it.isNotBlank() },
            telemetryUnknownReasons = unknownReasons,
        )
    }
}
