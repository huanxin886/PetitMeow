package com.aliothmoon.maafw.runner

import java.util.Locale

/**
 * 本地视觉推理计算后端档位，与 C++ `PETIT_INFERENCE_EP` 环境变量保持契约对齐：
 * - [AUTO]：默认推荐档位；当前默认路由至低功耗防自旋 CPU EP（避免移动端 XNNPACK 忙等与 3D 游戏抢核发热）；
 * - [CPU]：稳定兼容档位；仅使用 CPU 后端。
 * 历史配置值（`"nnapi"` / `"xnnpack"` / `"ncnn"`）与未知值在解析层统一归一化为 [AUTO]。
 */
enum class InferenceEp(val wire: String) {
    AUTO("auto"),
    CPU("cpu");

    fun toSelectable(): InferenceEp = this

    companion object {
        val SELECTABLE_OPTIONS: List<InferenceEp> = listOf(AUTO, CPU)

        fun fromWire(raw: String?): InferenceEp = when (raw?.trim()?.lowercase(Locale.ROOT)) {
            "cpu" -> CPU
            else -> AUTO
        }

        fun resolveSelectable(raw: String?): InferenceEp = fromWire(raw)
    }
}
