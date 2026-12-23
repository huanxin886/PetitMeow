package com.aliothmoon.maafw.runner

import java.util.Locale

/**
 * 本地视觉推理计算后端档位，与 C++ `PETIT_INFERENCE_EP` 环境变量严格一致：
 * - [AUTO]：默认档位；Android 上对 NNAPI 做自检与精度/耗时校验，通过则启用，否则自动回退 XNNPACK；
 * - [NNAPI]：优先使用 Android NNAPI（触发精度异常或连续故障仍受运行时熔断保护回退 XNNPACK）；
 * - [XNNPACK]：固定走 CPU XNNPACK 加速后端；
 * - [CPU]：纯基础 CPU 后端（跳过 NNAPI/XNNPACK）；
 * - [NCNN]：向后兼容保留档位（供 MaaFramework OCR 侧或历史配置平滑读取，不破坏既有配置解析）。
 */
enum class InferenceEp(val wire: String) {
    AUTO("auto"),
    NNAPI("nnapi"),
    XNNPACK("xnnpack"),
    CPU("cpu"),
    NCNN("ncnn");

    companion object {
        /** 设置页主推的 4 个标准档位；[NCNN] 仅做历史配置兼容解析与回显。 */
        val SELECTABLE_OPTIONS: List<InferenceEp> = listOf(AUTO, NNAPI, XNNPACK, CPU)

        fun fromWire(raw: String?): InferenceEp = when (raw?.trim()?.lowercase(Locale.ROOT)) {
            "auto" -> AUTO
            "nnapi" -> NNAPI
            "xnnpack" -> XNNPACK
            "cpu" -> CPU
            "ncnn" -> NCNN
            else -> AUTO
        }
    }
}
