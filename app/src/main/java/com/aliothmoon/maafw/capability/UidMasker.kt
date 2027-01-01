package com.aliothmoon.maafw.capability

import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import io.github.huanxin886.petitmeow.core.media.UidMaskSpec
import kotlin.math.max
import kotlin.math.min

/**
 * 截屏右下角 UID 涂黑、调试网格叠加与 OCR UID 框过滤。
 *
 * 基准分辨率 1280x720 下游戏固定在右下角 (x=1010..1280, y=675..720) 显示玩家 UID，
 * 任意分辨率按宽高比例等比映射，避免高分屏或异形屏漏遮。
 */
object UidMasker {

    const val REF_WIDTH = UidMaskSpec.REF_WIDTH
    const val REF_HEIGHT = UidMaskSpec.REF_HEIGHT
    const val UID_MIN_X_720 = UidMaskSpec.UID_MIN_X_720
    const val UID_MIN_Y_720 = UidMaskSpec.UID_MIN_Y_720
    const val PHONE_UID_X_720 = UidMaskSpec.PHONE_UID_X_720
    const val PHONE_UID_Y_720 = UidMaskSpec.PHONE_UID_Y_720
    const val PHONE_UID_W_720 = UidMaskSpec.PHONE_UID_W_720
    const val PHONE_UID_H_720 = UidMaskSpec.PHONE_UID_H_720

    // 略微外扩的 OCR 识别容差区（配合数字/UID 特征使用，防边缘框偏移漏滤）
    private const val UID_FUZZY_X_720 = 960
    private const val UID_FUZZY_Y_720 = 650

    private val UID_LABEL_RE = Regex("""(?i)\buid\b\s*[:\uFF1A=]?\s*\d{4,}""")
    private val LONG_DIGITS_RE = Regex("""\d{6,}""")

    /**
     * 诊断与外发截图统一 UID 涂黑（fail-closed）：
     * 默认同时遮黑右下角常驻 UID `(1010..1280, 675..720)` 与游戏内手机标题栏 UID `(96..280, 148..196)`；
     * 若画面尺寸无效、必遮矩形为空或无法获得可写 ARGB_8888 位图，立即抛出异常，由外层 fail-closed 拦截上传。
     */
    fun maskDiagnosticUids(bitmap: Bitmap, includePhoneUid: Boolean = true): Bitmap {
        val w = bitmap.width
        val h = bitmap.height
        val rects = UidMaskSpec.computeDiagnosticMaskRects(w, h, includePhoneUid = includePhoneUid)
        check(rects.isNotEmpty() && rects.none { it.isEmpty }) {
            "Non-maskable screenshot dimensions: ${w}x${h}"
        }
        val out = if (bitmap.isMutable && bitmap.config == Bitmap.Config.ARGB_8888) {
            bitmap
        } else {
            checkNotNull(bitmap.copy(Bitmap.Config.ARGB_8888, true)) {
                "Failed to allocate mutable ARGB_8888 bitmap for UID masking (${w}x${h})"
            }
        }
        val canvas = Canvas(out)
        val paint = Paint().apply {
            color = Color.BLACK
            style = Paint.Style.FILL
            isAntiAlias = false
        }
        for (rect in rects) {
            canvas.drawRect(
                rect.left.toFloat(),
                rect.top.toFloat(),
                rect.right.toFloat(),
                rect.bottom.toFloat(),
                paint,
            )
        }
        return out
    }

    /** 归一 1280x720 下右下角与游戏内手机标题栏 UID 区域涂黑（兼容既有方法引用）；支持任意缩放比例 */
    fun maskBottomRightUid(bitmap: Bitmap): Bitmap = maskDiagnosticUids(bitmap, includePhoneUid = true)

    /** 叠加归一化 1280x720 坐标网格（支持 40px / 80px 等步长，用于校准定位） */
    fun drawGridOverlay(bitmap: Bitmap, stepPx: Int = 80): Bitmap {
        val out = if (bitmap.isMutable && bitmap.config == Bitmap.Config.ARGB_8888) {
            bitmap
        } else {
            bitmap.copy(Bitmap.Config.ARGB_8888, true) ?: bitmap
        }
        val w = out.width
        val h = out.height
        if (w <= 0 || h <= 0) return out
        val safeStep = stepPx.coerceIn(20, 320)
        val scaleX = w.toFloat() / REF_WIDTH
        val scaleY = h.toFloat() / REF_HEIGHT
        val canvas = Canvas(out)
        val majorPaint = Paint().apply {
            color = Color.argb(145, 0, 255, 180)
            strokeWidth = max(1f, scaleY)
            style = Paint.Style.STROKE
        }
        val minorPaint = Paint().apply {
            color = Color.argb(80, 255, 255, 255)
            strokeWidth = max(1f, scaleY * 0.75f)
            style = Paint.Style.STROKE
        }
        val labelPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.argb(220, 255, 240, 120)
            textSize = (11f * scaleY).coerceAtLeast(10f)
        }
        val labelBg = Paint().apply {
            color = Color.argb(135, 0, 0, 0)
            style = Paint.Style.FILL
        }

        val majorEvery = if (safeStep <= 40) 80 else safeStep
        var gx = safeStep
        while (gx < REF_WIDTH) {
            val px = gx * scaleX
            val isMajor = gx % majorEvery == 0
            canvas.drawLine(px, 0f, px, h.toFloat(), if (isMajor) majorPaint else minorPaint)
            if (isMajor) {
                val text = gx.toString()
                val tw = labelPaint.measureText(text)
                canvas.drawRect(px + 2f, 2f, px + tw + 6f, labelPaint.textSize + 5f, labelBg)
                canvas.drawText(text, px + 4f, labelPaint.textSize + 2f, labelPaint)
            }
            gx += safeStep
        }

        var gy = safeStep
        while (gy < REF_HEIGHT) {
            val py = gy * scaleY
            val isMajor = gy % majorEvery == 0
            canvas.drawLine(0f, py, w.toFloat(), py, if (isMajor) majorPaint else minorPaint)
            if (isMajor) {
                val text = gy.toString()
                val tw = labelPaint.measureText(text)
                canvas.drawRect(2f, py + 2f, tw + 6f, py + labelPaint.textSize + 5f, labelBg)
                canvas.drawText(text, 4f, py + labelPaint.textSize + 2f, labelPaint)
            }
            gy += safeStep
        }
        return out
    }

    /**
     * 纯 JVM 判定 OCR 命中框是否属于右下角 UID 水印区域。
     * [box] 为 `[x, y, w, h]`（像素坐标）。
     */
    fun isUidCornerBox(
        text: String,
        box: List<Int>,
        frameWidth: Int = REF_WIDTH,
        frameHeight: Int = REF_HEIGHT,
    ): Boolean {
        val safeW = frameWidth.coerceAtLeast(1)
        val safeH = frameHeight.coerceAtLeast(1)
        if (box.size < 4) return UID_LABEL_RE.containsMatchIn(text)

        val bx = box[0]
        val by = box[1]
        val bw = box[2].coerceAtLeast(0)
        val bh = box[3].coerceAtLeast(0)
        val x2 = bx + bw
        val y2 = by + bh

        // 归一化到 1280x720 空间进行比较
        val nx1 = bx.toDouble() * REF_WIDTH / safeW
        val ny1 = by.toDouble() * REF_HEIGHT / safeH
        val nx2 = x2.toDouble() * REF_WIDTH / safeW
        val ny2 = y2.toDouble() * REF_HEIGHT / safeH
        val ncx = (nx1 + nx2) * 0.5
        val ncy = (ny1 + ny2) * 0.5

        // 显式 UID 标签命中且位于下半屏或手机标题栏区域直接过滤
        if (UID_LABEL_RE.containsMatchIn(text) && (ncy >= 500.0 ||
                (ncx >= PHONE_UID_X_720 && ncx <= PHONE_UID_X_720 + PHONE_UID_W_720 &&
                    ncy >= PHONE_UID_Y_720 && ncy <= PHONE_UID_Y_720 + PHONE_UID_H_720))
        ) {
            return true
        }

        // 游戏内手机标题栏 UID 区域内的长数字命中同样过滤
        val phoneRect = UidMaskSpec.computePhoneMaskRect(safeW, safeH)
        if (!phoneRect.isEmpty && LONG_DIGITS_RE.containsMatchIn(text.trim())) {
            val phoneOvW = max(0, min(x2, phoneRect.right) - max(bx, phoneRect.left))
            val phoneOvH = max(0, min(y2, phoneRect.bottom) - max(by, phoneRect.top))
            val rawArea = max(1, bw * bh)
            if (phoneOvW.toLong() * phoneOvH.toLong() * 100L >= rawArea.toLong() * 35L) {
                return true
            }
        }

        // 中心或主要面积落在硬 UID 区域 (1010..1280, 675..720) 内：无论 OCR 是否误识均过滤
        if (ncx >= UID_MIN_X_720 && ncy >= UID_MIN_Y_720) {
            return true
        }
        val overlapW = max(0.0, min(nx2, REF_WIDTH.toDouble()) - max(nx1, UID_MIN_X_720.toDouble()))
        val overlapH = max(0.0, min(ny2, REF_HEIGHT.toDouble()) - max(ny1, UID_MIN_Y_720.toDouble()))
        val boxArea = max(1.0, (nx2 - nx1) * (ny2 - ny1))
        val overlapRatio = (overlapW * overlapH) / boxArea
        if (overlapRatio >= 0.35) {
            return true
        }

        // 略微外扩的边缘容差区 + 数字特征
        if (nx2 >= UID_FUZZY_X_720 && ny2 >= UID_FUZZY_Y_720 && ncx >= UID_FUZZY_X_720 && ncy >= UID_FUZZY_Y_720) {
            val trimmed = text.trim()
            if (UID_LABEL_RE.containsMatchIn(trimmed) || LONG_DIGITS_RE.containsMatchIn(trimmed)) {
                return true
            }
        }
        return false
    }

    /** 计算任意分辨率下的右下角 UID 像素矩形 `[x, y, w, h]`（委托 [UidMaskSpec] 单一权威几何）。 */
    fun uidRectPx(frameWidth: Int, frameHeight: Int): List<Int> {
        val rect = UidMaskSpec.computeMaskRect(frameWidth.coerceAtLeast(1), frameHeight.coerceAtLeast(1))
        return listOf(rect.x, rect.y, rect.width, rect.height)
    }

    /** 计算任意分辨率下的游戏内手机标题栏 UID 像素矩形 `[x, y, w, h]`（委托 [UidMaskSpec]）。 */
    fun phoneUidRectPx(frameWidth: Int, frameHeight: Int): List<Int> {
        val rect = UidMaskSpec.computePhoneMaskRect(frameWidth.coerceAtLeast(1), frameHeight.coerceAtLeast(1))
        return listOf(rect.x, rect.y, rect.width, rect.height)
    }
}
