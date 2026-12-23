package io.github.huanxin886.petitmeow.core.media

import kotlin.math.floor

/**
 * 像素坐标系下的右下角 UID 涂黑矩形（`[x, y, width, height]`，右边界与下边界延伸至画面边缘）。
 */
data class UidMaskRect(
    val x: Int,
    val y: Int,
    val width: Int,
    val height: Int,
) {
    val left: Int get() = x
    val top: Int get() = y
    val right: Int get() = x + width
    val bottom: Int get() = y + height
    val isEmpty: Boolean get() = width <= 0 || height <= 0
}

/**
 * 跨端单一权威右下角 UID 涂黑几何规范（纯 JVM，零 Android 依赖）。
 *
 * 与 C++ L0 `agent/include/petit/common/vision/uid_mask.hpp` 1:1 严格对齐：
 * - 基准分辨率 1280x720 下游戏固定在右下角 `(x=1010..1280, y=675..720)` 显示玩家 UID；
 * - 任意分辨率使用 IEEE-754 `Double` 向下取整等比映射起点并钳位至 `[0, dim]`，
 *   确保高分屏、缩放图与异形屏跨端涂黑区域逐像素一致且不漏遮边缘。
 */
object UidMaskSpec {
    const val REF_WIDTH: Int = 1280
    const val REF_HEIGHT: Int = 720
    const val UID_MIN_X_720: Int = 1010
    const val UID_MIN_Y_720: Int = 675

    const val OPAQUE_BLACK_ARGB: Int = 0xFF000000.toInt()

    /**
     * 计算 `[width] x [height]` 画面中右下角 UID 涂黑矩形。
     * 非正宽高返回空矩形 `(0, 0, 0, 0)`。
     */
    fun computeMaskRect(width: Int, height: Int): UidMaskRect {
        if (width <= 0 || height <= 0) {
            return UidMaskRect(0, 0, 0, 0)
        }
        val left = floor(width.toDouble() * (UID_MIN_X_720.toDouble() / REF_WIDTH.toDouble()))
            .toInt()
            .coerceIn(0, width)
        val top = floor(height.toDouble() * (UID_MIN_Y_720.toDouble() / REF_HEIGHT.toDouble()))
            .toInt()
            .coerceIn(0, height)
        return UidMaskRect(
            x = left,
            y = top,
            width = (width - left).coerceAtLeast(0),
            height = (height - top).coerceAtLeast(0),
        )
    }

    /**
     * 纯 JVM ARGB 像素数组涂黑：返回新数组，不修改调用方原数组，将 [computeMaskRect] 内像素置为不透明纯黑。
     */
    fun maskArgbPixels(
        pixels: IntArray,
        width: Int,
        height: Int,
        fillArgb: Int = OPAQUE_BLACK_ARGB,
    ): IntArray {
        val out = pixels.copyOf()
        if (width <= 0 || height <= 0) return out
        val totalPixels = width.toLong() * height.toLong()
        if (totalPixels <= 0L || pixels.size.toLong() < totalPixels) return out
        val rect = computeMaskRect(width, height)
        if (rect.isEmpty) return out
        for (y in rect.top until rect.bottom) {
            val rowStart = y * width
            for (x in rect.left until rect.right) {
                out[rowStart + x] = fillArgb
            }
        }
        return out
    }
}
