package com.aliothmoon.maafw.runner

import java.util.Locale

/**
 * 本地视觉推理计算后端档位，与 C++ `PETIT_INFERENCE_EP` 环境变量保持契约对齐：
 * - [CPU]：默认档位；稳定、零冷启探针等待；
 * - [NNAPI]：实验性 Android NNAPI 硬件加速（部分厂商驱动遇异常将自动回退 CPU）；
 * - [AUTO] / [XNNPACK] / [NCNN]：已下线的历史枚举保留，仅用于遥测白名单反序列化兼容，
 *   设置读取与环境变量注入时统一通过 [fromWire] / [toSelectable] 平滑规整为 [CPU]。
 */
enum class InferenceEp(val wire: String) {
    AUTO("auto"),
    NNAPI("nnapi"),
    XNNPACK("xnnpack"),
    CPU("cpu"),
    NCNN("ncnn");

    /** 将任意枚举档位规范化为当前真实可选档位（仅保留 [NNAPI]，其余历史档位一律落至 [CPU]）。 */
    fun toSelectable(): InferenceEp = if (this == NNAPI) NNAPI else CPU

    companion object {
        /** 设置页真实可选的两档推理后端；默认首项为 [CPU]。 */
        val SELECTABLE_OPTIONS: List<InferenceEp> = listOf(CPU, NNAPI)

        /** 将持久化或外部配置值规整为真实生效档位；历史 `"auto"` / `"xnnpack"` / `"ncnn"` 及非法值均平滑映射至 [CPU]。 */
        fun fromWire(raw: String?): InferenceEp = when (raw?.trim()?.lowercase(Locale.ROOT)) {
            "nnapi" -> NNAPI
            "cpu", "auto", "xnnpack", "ncnn" -> CPU
            else -> CPU
        }

        /** [fromWire] 的显式语义别名，用于强调返回结果必在 [SELECTABLE_OPTIONS] 之内。 */
        fun resolveSelectable(raw: String?): InferenceEp = fromWire(raw)
    }
}
