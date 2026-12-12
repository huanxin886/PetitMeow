package com.aliothmoon.maafw.runner

import android.content.Context
import android.os.Build
import android.util.DisplayMetrics
import android.view.WindowManager
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.domain.RunMode
import java.security.MessageDigest

/** 虚拟屏尺寸；预览 SurfaceView 的 fixed size 也用它 */
data class DisplayResolution(val width: Int, val height: Int) {
    val aspectRatio: Float
        get() = if (height > 0) width.toFloat() / height else 1f
}

/**
 * 后台模式虚拟屏的一档预设：尺寸连同 dpi 一起定
 *
 * 用户在预设里显式选，不由 PI controller 的 display_* 推导——那三个字段
 * 解析后无人消费，见 docs/pi-compatibility.md
 */
data class ResolutionPreset(val label: String, val resolution: DisplayResolution, val dpi: Int) {
    /** 持久化身份：尺寸与 dpi 定了预设就定了，不另设 id；profile 改了其中一项，已选的用户回到默认档 */
    val id: String get() = "${resolution.width}x${resolution.height}@$dpi"
}

/** 分辨率选择策略：跟随资源建议 vs 手动固定（手动优先，模板切换不得覆盖） */
enum class DisplayResolutionPolicy(val wire: String) {
    FOLLOW_RESOURCE("follow_resource"),
    MANUAL_FIXED("manual"),
    ;

    companion object {
        fun fromWire(raw: String?): DisplayResolutionPolicy = when (raw?.trim()?.lowercase()) {
            MANUAL_FIXED.wire -> MANUAL_FIXED
            else -> FOLLOW_RESOURCE
        }
    }
}

/** 自定义分辨率与 DPI 校验失败原因码（就地提示，严禁无声裁剪） */
enum class DisplayResolutionErrorCode {
    NON_POSITIVE_DIMENSIONS,
    NOT_LANDSCAPE,
    DPI_OUT_OF_RANGE,
    EDGE_TOO_SMALL,
    BUFFER_MULTIPLICATION_OVERFLOW,
    EDGE_EXCEEDS_MAX,
    PIXELS_EXCEED_MAX,
    MEMORY_BUDGET_EXCEEDED,
    MALFORMED_SPEC,
}

/** 经校验的后台虚拟屏档位规格 */
data class DisplayProfileSpec(
    val width: Int,
    val height: Int,
    val dpi: Int,
    val label: String = "${width}×${height}",
    val isCustom: Boolean = true,
) {
    val id: String get() = "${width}x${height}@$dpi"
    fun toPreset(): ResolutionPreset = ResolutionPreset(label, DisplayResolution(width, height), dpi)
}

sealed interface DisplayResolutionValidationResult {
    data class Valid(
        val spec: DisplayProfileSpec,
        val estimatedBufferBytes: Long,
    ) : DisplayResolutionValidationResult

    data class Invalid(
        val code: DisplayResolutionErrorCode,
        val message: String,
    ) : DisplayResolutionValidationResult
}

/**
 * 自定义宽高与 DPI 边界校验器
 *
 * 规则：正整数、横屏宽>高、DPI 120..640（对齐构建端校验）、校验最大边、像素上限、
 * RGBA/BGR 缓冲区乘法溢出（原生 FrameInfo.length 为 uint32_t 且 ImageReader 为 5 槽 RGBA + 3 槽 BGR）
 * 以及设备内存预算；非法值一律显式拒绝，不做静默裁剪。
 */
object DisplayResolutionValidator {

    const val MIN_DPI = 120
    const val MAX_DPI = 640
    const val MIN_WIDTH_PX = 320
    const val MIN_HEIGHT_PX = 240
    const val DEFAULT_MAX_EDGE_PX = 4096
    const val DEFAULT_MAX_PIXELS = 3840L * 2160L
    // AImageReader maxImages=5 (RGBA8888=4B/px) + FrameBuffer 3 槽 (BGR888=3B/px) = 29B/px
    const val IMAGE_READER_SLOTS = 5L
    const val FRAME_BUFFER_SLOTS = 3L
    const val BYTES_PER_PIXEL_TOTAL = IMAGE_READER_SLOTS * 4L + FRAME_BUFFER_SLOTS * 3L
    const val DEFAULT_MEMORY_BUDGET_BYTES = 256L * 1024L * 1024L

    data class Limits(
        val maxEdgePx: Int = DEFAULT_MAX_EDGE_PX,
        val maxPixels: Long = DEFAULT_MAX_PIXELS,
        val memoryBudgetBytes: Long = DEFAULT_MEMORY_BUDGET_BYTES,
    )

    fun estimatedBufferBytes(width: Int, height: Int): Long? {
        if (width <= 0 || height <= 0) return null
        val w = width.toLong()
        val h = height.toLong()
        if (w > Long.MAX_VALUE / h) return null
        val pixels = w * h
        if (pixels > Long.MAX_VALUE / BYTES_PER_PIXEL_TOTAL) return null
        return pixels * BYTES_PER_PIXEL_TOTAL
    }

    fun validate(
        width: Int,
        height: Int,
        dpi: Int,
        limits: Limits = Limits(),
        label: String? = null,
        isCustom: Boolean = true,
    ): DisplayResolutionValidationResult {
        if (width <= 0 || height <= 0) {
            return DisplayResolutionValidationResult.Invalid(
                DisplayResolutionErrorCode.NON_POSITIVE_DIMENSIONS,
                "width and height must be positive integers: ${width}x${height}",
            )
        }
        if (width <= height) {
            return DisplayResolutionValidationResult.Invalid(
                DisplayResolutionErrorCode.NOT_LANDSCAPE,
                "virtual display requires landscape orientation (width > height): ${width}x${height}",
            )
        }
        if (dpi !in MIN_DPI..MAX_DPI) {
            return DisplayResolutionValidationResult.Invalid(
                DisplayResolutionErrorCode.DPI_OUT_OF_RANGE,
                "dpi must be in $MIN_DPI..$MAX_DPI: $dpi",
            )
        }
        if (width < MIN_WIDTH_PX || height < MIN_HEIGHT_PX) {
            return DisplayResolutionValidationResult.Invalid(
                DisplayResolutionErrorCode.EDGE_TOO_SMALL,
                "dimensions below minimum ${MIN_WIDTH_PX}x${MIN_HEIGHT_PX}: ${width}x${height}",
            )
        }

        val wLong = width.toLong()
        val hLong = height.toLong()
        // 单帧 RGBA8888 字节数与行步幅不能突破 32 位上限，且总缓冲乘法不能溢出 Long
        if (wLong > Int.MAX_VALUE / 4L || wLong > Long.MAX_VALUE / hLong) {
            return DisplayResolutionValidationResult.Invalid(
                DisplayResolutionErrorCode.BUFFER_MULTIPLICATION_OVERFLOW,
                "buffer size calculation overflows for ${width}x${height}",
            )
        }
        val pixels = wLong * hLong
        if (pixels > Int.MAX_VALUE / 4L || pixels > Long.MAX_VALUE / BYTES_PER_PIXEL_TOTAL) {
            return DisplayResolutionValidationResult.Invalid(
                DisplayResolutionErrorCode.BUFFER_MULTIPLICATION_OVERFLOW,
                "frame buffer byte count overflows 32-bit RGBA limit for ${width}x${height}",
            )
        }

        if (width > limits.maxEdgePx || height > limits.maxEdgePx) {
            return DisplayResolutionValidationResult.Invalid(
                DisplayResolutionErrorCode.EDGE_EXCEEDS_MAX,
                "edge exceeds max ${limits.maxEdgePx}px: ${width}x${height}",
            )
        }
        if (pixels > limits.maxPixels) {
            return DisplayResolutionValidationResult.Invalid(
                DisplayResolutionErrorCode.PIXELS_EXCEED_MAX,
                "pixel count $pixels exceeds max ${limits.maxPixels}",
            )
        }
        val bytes = pixels * BYTES_PER_PIXEL_TOTAL
        if (bytes > limits.memoryBudgetBytes) {
            return DisplayResolutionValidationResult.Invalid(
                DisplayResolutionErrorCode.MEMORY_BUDGET_EXCEEDED,
                "estimated buffer memory ${bytes}B exceeds budget ${limits.memoryBudgetBytes}B",
            )
        }

        return DisplayResolutionValidationResult.Valid(
            spec = DisplayProfileSpec(
                width = width,
                height = height,
                dpi = dpi,
                label = label?.takeIf { it.isNotBlank() } ?: "${width}×${height}",
                isCustom = isCustom,
            ),
            estimatedBufferBytes = bytes,
        )
    }

    /** 解析 `WIDTHxHEIGHT@DPI` 自定义 ID；格式错误或越界均返回 Invalid */
    fun parseCustomId(
        rawId: String?,
        limits: Limits = Limits(),
    ): DisplayResolutionValidationResult {
        val text = rawId?.trim().orEmpty()
        val match = CUSTOM_ID_REGEX.matchEntire(text)
            ?: return DisplayResolutionValidationResult.Invalid(
                DisplayResolutionErrorCode.MALFORMED_SPEC,
                "invalid resolution spec: $rawId",
            )
        val w = match.groupValues[1].toIntOrNull()
        val h = match.groupValues[2].toIntOrNull()
        val dpi = match.groupValues[3].toIntOrNull()
        if (w == null || h == null || dpi == null) {
            return DisplayResolutionValidationResult.Invalid(
                DisplayResolutionErrorCode.BUFFER_MULTIPLICATION_OVERFLOW,
                "numeric overflow parsing resolution spec: $rawId",
            )
        }
        return validate(w, h, dpi, limits = limits, isCustom = true)
    }

    private val CUSTOM_ID_REGEX = Regex("""^(\d+)[xX](\d+)@(\d+)$""")
}

/** 分辨率 ID 查找结果：未知 ID 显式暴露，禁止无提示伪装为成功应用 */
sealed interface ResolutionLookupResult {
    data class PresetMatched(val preset: ResolutionPreset) : ResolutionLookupResult
    data class CustomValid(val preset: ResolutionPreset) : ResolutionLookupResult
    data class Defaulted(val preset: ResolutionPreset) : ResolutionLookupResult
    data class UnknownId(
        val requestedId: String,
        val fallback: ResolutionPreset,
        val reason: String,
    ) : ResolutionLookupResult

    val effectivePreset: ResolutionPreset
        get() = when (this) {
            is PresetMatched -> preset
            is CustomValid -> preset
            is Defaulted -> preset
            is UnknownId -> fallback
        }
}

/**
 * 可选的预设列表：打包配方（build profile 的 `display.presets`）写了就整体替换内置两档，第一项是默认
 *
 * 配方的校验（横屏、dpi 范围、不重复）在构建期做完，这里只拆 `label|width|height|dpi`，拆不开的跳过
 */
object ResolutionPresets {

    val builtIn: List<ResolutionPreset> = listOf(
        ResolutionPreset("720P", DisplayResolution(1280, 720), 240),
        ResolutionPreset("1080P", DisplayResolution(1920, 1080), 280),
    )

    /** 自定义分辨率快捷填写候选（不替换内置预设，首项提供 1600×900） */
    val customQuickFills: List<ResolutionPreset> = listOf(
        ResolutionPreset("1600×900", DisplayResolution(1600, 900), 260),
        ResolutionPreset("2K", DisplayResolution(2560, 1440), 320),
        ResolutionPreset("20:9", DisplayResolution(2400, 1080), 280),
    )

    val available: List<ResolutionPreset> by lazy { parse(BuildConfig.MAFW_RESOLUTION_PRESETS.toList()).ifEmpty { builtIn } }

    val default: ResolutionPreset get() = available.first()

    /** 存的 id 为空或已不在列表里（换了配方）时落到默认档；保留既有语义供旧调用方兼容 */
    fun resolve(id: String?): ResolutionPreset = available.find { it.id == id } ?: default

    /**
     * 显式解析分辨率 ID：区分内置/配方预设命中、合法自定义规格、空值默认与未知/非法 ID。
     * 未知 ID 返回 [ResolutionLookupResult.UnknownId]，调用方必须提示用户而非当成功。
     */
    fun resolveDetailed(
        id: String?,
        allowCustom: Boolean = true,
        limits: DisplayResolutionValidator.Limits = DisplayResolutionValidator.Limits(),
        presets: List<ResolutionPreset> = available,
    ): ResolutionLookupResult {
        val fallback = presets.firstOrNull() ?: builtIn.first()
        if (id.isNullOrBlank()) return ResolutionLookupResult.Defaulted(fallback)

        presets.find { it.id == id }?.let { return ResolutionLookupResult.PresetMatched(it) }

        if (allowCustom) {
            when (val parsed = DisplayResolutionValidator.parseCustomId(id, limits)) {
                is DisplayResolutionValidationResult.Valid ->
                    return ResolutionLookupResult.CustomValid(parsed.spec.toPreset())
                is DisplayResolutionValidationResult.Invalid ->
                    return ResolutionLookupResult.UnknownId(
                        requestedId = id,
                        fallback = fallback,
                        reason = "${parsed.code.name}: ${parsed.message}",
                    )
            }
        }
        return ResolutionLookupResult.UnknownId(
            requestedId = id,
            fallback = fallback,
            reason = "UNKNOWN_PRESET_ID",
        )
    }

    internal fun parse(encoded: List<String>): List<ResolutionPreset> = encoded.mapNotNull { entry ->
        val parts = entry.split('|')
        if (parts.size != 4) return@mapNotNull null
        val (width, height, dpi) = parts.drop(1).map { it.toIntOrNull() ?: return@mapNotNull null }
        ResolutionPreset(parts[0], DisplayResolution(width, height), dpi)
    }
}

/**
 * 后台虚拟屏分辨率配置状态：区分「所选待生效」「上次验证通过」「本轮已冻结生效」与选择策略。
 * 运行中修改只更新 [selected]，不直接篡改 [activeForCurrentRun]（下一次启动生效）。
 */
data class DisplayResolutionConfigState(
    val policy: DisplayResolutionPolicy = DisplayResolutionPolicy.FOLLOW_RESOURCE,
    val selected: ResolutionPreset = ResolutionPresets.default,
    val lastVerified: ResolutionPreset? = null,
    val activeForCurrentRun: ResolutionPreset? = null,
    val legacyFollowNoticePending: Boolean = false,
) {
    /** 运行中修改了档位且尚未应用到当前运行轮次 */
    val hasPendingChangeForNextRun: Boolean
        get() = activeForCurrentRun != null && activeForCurrentRun.id != selected.id

    fun withSelected(
        next: ResolutionPreset,
        pinManual: Boolean = false,
    ): DisplayResolutionConfigState = copy(
        selected = next,
        policy = if (pinManual) DisplayResolutionPolicy.MANUAL_FIXED else policy,
    )

    fun withPolicy(nextPolicy: DisplayResolutionPolicy): DisplayResolutionConfigState = copy(
        policy = nextPolicy,
        legacyFollowNoticePending = false,
    )

    fun markVerified(verified: ResolutionPreset): DisplayResolutionConfigState = copy(
        lastVerified = verified,
    )
}

/** 资源切换后的分辨率联动结果：手动固定模式只返回兼容性提示，不覆盖所选档位 */
data class ResourceSelectionOutcome(
    val state: DisplayResolutionConfigState,
    val compatibilityHint: String? = null,
)

/** 一轮运行开始时冻结的后台显示配置，延迟启动/重试/任务切片均消费同一份快照 */
data class FrozenDisplayConfig(
    val width: Int,
    val height: Int,
    val dpi: Int,
    val presetId: String,
    val policySource: String,
    val strictVerification: Boolean,
    val lastVerifiedFallbackId: String?,
    val configHash: String,
)

/** 入口、定时任务与 MCP 共用的有效显示解析结果 */
sealed interface EffectiveDisplayPlan {
    /** 前台主屏或无障碍模式：明确使用主屏几何，禁用后台虚拟屏自定义选项 */
    data class PrimaryMainScreen(val modeLabel: String) : EffectiveDisplayPlan

    /** 后台独立虚拟屏：携带冻结配置 */
    data class BackgroundVirtual(val frozen: FrozenDisplayConfig) : EffectiveDisplayPlan
}

/** 唯一显示配置解析入口：供 UI、SessionViewModel、定时任务与 MCP 共用 */
object DisplayResolutionResolver {

    /** 从资源名或路径推断建议高度（1080P / 720P），推不出返回 null */
    fun inferResourceTargetHeight(resourceName: String, resourcePaths: List<String>): Int? = when {
        resourceName.contains("1080", ignoreCase = true) ||
            resourcePaths.any { it.contains("1080", ignoreCase = true) } -> 1080
        resourceName == "default" ||
            resourceName.contains("720", ignoreCase = true) -> 720
        else -> null
    }

    /**
     * 切换资源模板时的统一联动规则：
     * - [DisplayResolutionPolicy.MANUAL_FIXED]：绝不覆盖 [DisplayResolutionConfigState.selected]，仅在高度不匹配时给出提醒；
     * - [DisplayResolutionPolicy.FOLLOW_RESOURCE]：按建议高度匹配可用预设。
     */
    fun onResourceSelected(
        state: DisplayResolutionConfigState,
        resourceName: String,
        resourcePaths: List<String>,
        availablePresets: List<ResolutionPreset> = ResolutionPresets.available,
    ): ResourceSelectionOutcome {
        val suggestedHeight = inferResourceTargetHeight(resourceName, resourcePaths)
        if (state.policy == DisplayResolutionPolicy.MANUAL_FIXED) {
            val hint = if (suggestedHeight != null && state.selected.resolution.height != suggestedHeight) {
                "manual_resolution_differs_from_resource_${suggestedHeight}p"
            } else {
                null
            }
            return ResourceSelectionOutcome(state = state, compatibilityHint = hint)
        }
        val matched = suggestedHeight?.let { h ->
            availablePresets.find { it.resolution.height == h }
        }
        return if (matched != null) {
            ResourceSelectionOutcome(state = state.copy(selected = matched), compatibilityHint = null)
        } else {
            ResourceSelectionOutcome(state = state, compatibilityHint = null)
        }
    }

    /** 冻结本轮显示配置；前台与无障碍模式明确走主屏几何 */
    fun freezeForRun(
        state: DisplayResolutionConfigState,
        runMode: RunMode,
        isAccessibility: Boolean = false,
        strictVerification: Boolean = true,
    ): EffectiveDisplayPlan {
        if (isAccessibility) return EffectiveDisplayPlan.PrimaryMainScreen("accessibility")
        if (runMode != RunMode.BACKGROUND) return EffectiveDisplayPlan.PrimaryMainScreen("foreground")

        val target = state.selected
        val w = target.resolution.width
        val h = target.resolution.height
        val dpi = target.dpi
        val hashInput = "bg:${w}x${h}@${dpi}:${state.policy.wire}:strict=$strictVerification"
        return EffectiveDisplayPlan.BackgroundVirtual(
            FrozenDisplayConfig(
                width = w,
                height = h,
                dpi = dpi,
                presetId = target.id,
                policySource = state.policy.wire,
                strictVerification = strictVerification,
                lastVerifiedFallbackId = state.lastVerified?.id,
                configHash = shortSha256(hashInput),
            ),
        )
    }

    /** 恢复最近一次验证通过的配置；从未验证过时返回 null */
    fun restoreLastVerified(state: DisplayResolutionConfigState): DisplayResolutionConfigState? {
        val verified = state.lastVerified ?: return null
        return state.copy(selected = verified)
    }

    /** 是否属于内置标准 16:9 预设尺寸（720P / 1080P） */
    fun isStandardBuiltInSize(width: Int, height: Int): Boolean =
        ResolutionPresets.builtIn.any { it.resolution.width == width && it.resolution.height == height }

    private fun shortSha256(input: String): String {
        val digest = MessageDigest.getInstance("SHA-256").digest(input.toByteArray(Charsets.UTF_8))
        return digest.take(8).joinToString("") { "%02x".format(it) }
    }
}

/**
 * 设备屏幕尺寸：API 30+ 用 maximumWindowMetrics，
 * 旧版回退 getRealMetrics。首页「分辨率」展示用，与运行模式 / 虚拟屏偏好无关
 */
fun screenSize(context: Context): DisplayResolution {
    val wm = context.getSystemService(Context.WINDOW_SERVICE) as WindowManager
    val (w, h) = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
        val bounds = wm.maximumWindowMetrics.bounds
        bounds.width() to bounds.height()
    } else {
        val dm = DisplayMetrics()
        @Suppress("DEPRECATION")
        wm.defaultDisplay.getRealMetrics(dm)
        dm.widthPixels to dm.heightPixels
    }
    return DisplayResolution(w, h)
}
