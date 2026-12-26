package com.aliothmoon.maafw.runner

import java.util.Locale

/**
 * 本地视觉推理计算后端档位，与 C++ `PETIT_INFERENCE_EP` 环境变量保持契约对齐：
 * - [AUTO]：默认推荐档位；极速模型优先 NCNN (FP16) 异常自动回退 ORT INT8，经典模型走防自旋 ORT CPU；
 * - [NCNN]：显式优先 NCNN 极速加速（作用于已开启的手机极速模型，未开启或不可用时回退 ORT CPU）；
 * - [CPU]：稳定兼容档位；全局仅使用 Stock ORT CPU（极速模型也跳过 NCNN 走同构 ONNX）。
 * 历史已下线配置值（`"nnapi"` / `"xnnpack"`）与未知值在解析层统一归一化为 [AUTO]。
 */
enum class InferenceEp(val wire: String) {
    AUTO("auto"),
    NCNN("ncnn"),
    CPU("cpu");

    fun toSelectable(): InferenceEp = this

    companion object {
        val SELECTABLE_OPTIONS: List<InferenceEp> = listOf(AUTO, NCNN, CPU)

        fun fromWire(raw: String?): InferenceEp = when (raw?.trim()?.lowercase(Locale.ROOT)) {
            "cpu" -> CPU
            "ncnn" -> NCNN
            else -> AUTO
        }

        fun resolveSelectable(raw: String?): InferenceEp = fromWire(raw)
    }
}
