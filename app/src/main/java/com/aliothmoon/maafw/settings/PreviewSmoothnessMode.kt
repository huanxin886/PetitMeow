package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.bridge.NativeBridgeLib
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.doubleOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlin.math.roundToInt

/**
 * 内置预览稳帧与光流补帧模式（App 级全局危险性设置，默认严格 OFF，零旧键别名）。
 *
 * 严禁加入 `resource/interface.json` 或跨设备便携导出白名单（与本机 GPU/驱动强绑定）。
 */
enum class PreviewSmoothnessMode(val nativeMode: Int) {
    /** 原画直通（默认）：零额外观测与 GPU 开销，按最新帧直接上屏 */
    OFF(NativeBridgeLib.PREVIEW_MODE_OFF),

    /** 真帧稳帧（实验性）：仅对真实帧按 VSync 节奏稳帧，不合成插值帧 */
    REAL_FRAME_PACING(NativeBridgeLib.PREVIEW_MODE_REAL_FRAME_PACING),

    /** 光流补帧 60 FPS（危险）：GLES 3.0 低分辨块匹配/光流中点插帧，上限 60 FPS */
    OPTICAL_FLOW_60FPS(NativeBridgeLib.PREVIEW_MODE_OPTICAL_FLOW_60FPS),

    /** 光流补帧 120 FPS（高风险）：需 >=90Hz 高刷屏，支持多子帧光流缓存复用，上限 120 FPS */
    OPTICAL_FLOW_120FPS(NativeBridgeLib.PREVIEW_MODE_OPTICAL_FLOW_120FPS);

    val requiresRiskConfirmation: Boolean
        get() = this != OFF

    val isOpticalFlow: Boolean
        get() = this == OPTICAL_FLOW_60FPS || this == OPTICAL_FLOW_120FPS

    val maxTargetFps: Int
        get() = when (this) {
            OPTICAL_FLOW_120FPS -> 120
            OPTICAL_FLOW_60FPS -> 60
            REAL_FRAME_PACING, OFF -> 0
        }

    companion object {
        fun parse(raw: String?): PreviewSmoothnessMode = when (raw) {
            OFF.name -> OFF
            REAL_FRAME_PACING.name -> REAL_FRAME_PACING
            OPTICAL_FLOW_60FPS.name -> OPTICAL_FLOW_60FPS
            OPTICAL_FLOW_120FPS.name -> OPTICAL_FLOW_120FPS
            else -> OFF
        }
    }
}

/**
 * 解析自原生 `getPreviewStatusJson()` 的实时状态快照，供预览双态 FPS 角标如实呈现。
 */
data class PreviewStatusSnapshot(
    val requestedMode: String = "passthrough_off",
    val effectiveMode: String = "passthrough_off",
    val effectiveReason: String = "default_off",
    val touchActive: Boolean = false,
    val thermalThrottle: Boolean = false,
    val thermalCritical: Boolean = false,
    val pipOrHidden: Boolean = false,
    val staleGuardBlocked: Boolean = false,
    val gles3Active: Boolean = false,
    val displayRefreshHz: Double? = null,
) {
    val isDegraded: Boolean
        get() = requestedMode != "passthrough_off" && effectiveMode != requestedMode

    val isOpticalFlow120Active: Boolean
        get() = effectiveMode == "optical_flow_120fps"

    val isOpticalFlowActive: Boolean
        get() = effectiveMode == "optical_flow_60fps" || effectiveMode == "optical_flow_120fps"

    val effectiveMaxFps: Int
        get() = when (effectiveMode) {
            "optical_flow_120fps" -> {
                val hz = displayRefreshHz
                if (hz != null && hz.isFinite() && hz > 0.0) minOf(120, hz.roundToInt()) else 120
            }
            "optical_flow_60fps" -> 60
            else -> 0
        }

    val isPacingActive: Boolean
        get() = effectiveMode == "real_frame_pacing"

    companion object {
        fun parseOrNull(rawJson: String?): PreviewStatusSnapshot? {
            if (rawJson.isNullOrBlank()) return null
            return runCatching {
                val obj = Json.parseToJsonElement(rawJson).jsonObject
                PreviewStatusSnapshot(
                    requestedMode = obj["requestedMode"]?.jsonPrimitive?.contentOrNull ?: "passthrough_off",
                    effectiveMode = obj["effectiveMode"]?.jsonPrimitive?.contentOrNull ?: "passthrough_off",
                    effectiveReason = obj["effectiveReason"]?.jsonPrimitive?.contentOrNull ?: "default_off",
                    touchActive = obj["touchActive"]?.jsonPrimitive?.booleanOrNull ?: false,
                    thermalThrottle = obj["thermalThrottle"]?.jsonPrimitive?.booleanOrNull ?: false,
                    thermalCritical = obj["thermalCritical"]?.jsonPrimitive?.booleanOrNull ?: false,
                    pipOrHidden = obj["pipOrHidden"]?.jsonPrimitive?.booleanOrNull ?: false,
                    staleGuardBlocked = obj["staleGuardBlocked"]?.jsonPrimitive?.booleanOrNull ?: false,
                    gles3Active = obj["gles3Active"]?.jsonPrimitive?.booleanOrNull ?: false,
                    displayRefreshHz = obj["displayRefreshHz"]?.jsonPrimitive?.doubleOrNull,
                )
            }.getOrNull()
        }
    }
}
