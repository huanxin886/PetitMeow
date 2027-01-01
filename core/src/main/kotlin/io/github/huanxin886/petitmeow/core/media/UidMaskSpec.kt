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
 * 跨端单一权威 UID 涂黑几何规范（纯 JVM，零 Android 依赖）。
 *
 * 与 C++ L0 `agent/include/petit/common/vision/uid_mask.hpp` 及 `resource/data/diagnostic_images.json` 1:1 严格对齐：
 * - 基准分辨率 1280x720 下右下角常驻 UID 为 `(x=1010..1280, y=675..720)`，
 *   任意分辨率使用 IEEE-754 `Double` 向下取整等比映射起点并钳位至 `[0, dim]`；
 * - 游戏内手机标题栏 UID（上游 #1750 `phone_uid_roi: [96, 148, 184, 48]`）采用水平靠左、垂直居中的
 *   整数外扩取整算法，确保跨端逐像素一致且不漏遮边缘。
 */
object UidMaskSpec {
    const val REF_WIDTH: Int = 1280
    const val REF_HEIGHT: Int = 720
    const val UID_MIN_X_720: Int = 1010
    const val UID_MIN_Y_720: Int = 675

    const val PHONE_UID_X_720: Int = 96
    const val PHONE_UID_Y_720: Int = 148
    const val PHONE_UID_W_720: Int = 184
    const val PHONE_UID_H_720: Int = 48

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
     * 计算 `[width] x [height]` 画面中游戏内手机标题栏 UID 涂黑矩形（水平靠左、垂直居中，整数外扩取整）。
     * 非正宽高返回空矩形 `(0, 0, 0, 0)`。
     */
    fun computePhoneMaskRect(width: Int, height: Int): UidMaskRect {
        if (width <= 0 || height <= 0) {
            return UidMaskRect(0, 0, 0, 0)
        }
        val w = width.toLong()
        val h = height.toLong()
        val rw = REF_WIDTH.toLong()
        val rh = REF_HEIGHT.toLong()
        val widthLimited = w * rh <= h * rw
        val n = if (widthLimited) w else h
        val d = if (widthLimited) rw else rh
        val denom = 2L * d
        val x1Num = 2L * PHONE_UID_X_720.toLong() * n
        val x2Num = 2L * (PHONE_UID_X_720 + PHONE_UID_W_720).toLong() * n
        val y1Num = h * d + (2L * PHONE_UID_Y_720.toLong() - rh) * n
        val y2Num = h * d + (2L * (PHONE_UID_Y_720 + PHONE_UID_H_720).toLong() - rh) * n
        val left = floorDivLong(x1Num, denom).coerceIn(0L, w).toInt()
        val right = ceilDivLong(x2Num, denom).coerceIn(left.toLong(), w).toInt()
        val top = floorDivLong(y1Num, denom).coerceIn(0L, h).toInt()
        val bottom = ceilDivLong(y2Num, denom).coerceIn(top.toLong(), h).toInt()
        return UidMaskRect(
            x = left,
            y = top,
            width = (right - left).coerceAtLeast(0),
            height = (bottom - top).coerceAtLeast(0),
        )
    }

    /**
     * 返回诊断/导出截图必须涂黑的全部 UID 矩形列表（fail-closed：任一必遮区域为空则返回空列表）。
     */
    fun computeDiagnosticMaskRects(
        width: Int,
        height: Int,
        includePhoneUid: Boolean = true,
    ): List<UidMaskRect> {
        if (width <= 0 || height <= 0) return emptyList()
        val corner = computeMaskRect(width, height)
        if (corner.isEmpty) return emptyList()
        if (!includePhoneUid) return listOf(corner)
        val phone = computePhoneMaskRect(width, height)
        if (phone.isEmpty) return emptyList()
        return listOf(corner, phone)
    }

    /**
     * 纯 JVM ARGB 像素数组涂黑：返回新数组，不修改调用方原数组，将右下角 UID（及默认含手机标题栏 UID）置为不透明纯黑。
     */
    fun maskArgbPixels(
        pixels: IntArray,
        width: Int,
        height: Int,
        fillArgb: Int = OPAQUE_BLACK_ARGB,
        includePhoneUid: Boolean = true,
    ): IntArray {
        val out = pixels.copyOf()
        if (width <= 0 || height <= 0) return out
        val totalPixels = width.toLong() * height.toLong()
        if (totalPixels <= 0L || pixels.size.toLong() < totalPixels) return out
        val rects = computeDiagnosticMaskRects(width, height, includePhoneUid = includePhoneUid)
        if (rects.isEmpty()) return out
        for (rect in rects) {
            for (y in rect.top until rect.bottom) {
                val rowStart = y * width
                for (x in rect.left until rect.right) {
                    out[rowStart + x] = fillArgb
                }
            }
        }
        return out
    }

    private fun floorDivLong(num: Long, den: Long): Long {
        var q = num / den
        val r = num % den
        if (r != 0L && ((r < 0L) != (den < 0L))) {
            q -= 1L
        }
        return q
    }

    private fun ceilDivLong(num: Long, den: Long): Long {
        var q = num / den
        val r = num % den
        if (r != 0L && ((r > 0L) == (den > 0L))) {
            q += 1L
        }
        return q
    }
}
