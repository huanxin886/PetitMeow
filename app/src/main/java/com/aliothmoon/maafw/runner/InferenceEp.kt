package com.aliothmoon.maafw.runner

import java.util.Locale

/**
 * 本地视觉推理计算后端档位，与 C++ `PETIT_INFERENCE_EP` 环境变量保持契约对齐：
 * - [AUTO]：默认推荐档位；由 C++ 后端按 `NNAPI（隔离子进程自检）→ XNNPACK → CPU` 自动选优；
 * - [CPU]：稳定兼容档位；全程跳过硬件探测；
 * - [NNAPI]：实验性 Android NNAPI 硬件加速（部分厂商驱动遇异常将自动回退 CPU）；
 * - [XNNPACK] / [NCNN]：已下线的历史枚举保留，仅用于遥测白名单反序列化兼容，
 *   设置读取与环境变量注入时统一通过 [fromWire] / [toSelectable] 平滑归入 [AUTO]。
 */
enum class InferenceEp(val wire: String) {
    AUTO("auto"),
    NNAPI("nnapi"),
    XNNPACK("xnnpack"),
    CPU("cpu"),
    NCNN("ncnn");

    /** 将任意枚举档位规范化为当前真实可选三档；仅已下线的 [XNNPACK] / [NCNN] 归入 [AUTO]。 */
    fun toSelectable(): InferenceEp = when (this) {
        AUTO, CPU, NNAPI -> this
        XNNPACK, NCNN -> AUTO
    }

    companion object {
        /** 设置页真实可选的三档推理后端；默认首项为 [AUTO]。 */
        val SELECTABLE_OPTIONS: List<InferenceEp> = listOf(AUTO, CPU, NNAPI)

        /** 将持久化或外部配置值规整为真实生效档位；历史 `"xnnpack"` / `"ncnn"` 及空值/未知值均平滑映射至 [AUTO]。 */
        fun fromWire(raw: String?): InferenceEp = when (raw?.trim()?.lowercase(Locale.ROOT)) {
            "auto" -> AUTO
            "cpu" -> CPU
            "nnapi" -> NNAPI
            "xnnpack", "ncnn" -> AUTO
            else -> AUTO
        }

        /** [fromWire] 的显式语义别名，用于强调返回结果必在 [SELECTABLE_OPTIONS] 之内。 */
        fun resolveSelectable(raw: String?): InferenceEp = fromWire(raw)
    }
}
