package com.aliothmoon.maafw.ui.calibration

import androidx.compose.foundation.Canvas
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.StrokeJoin
import androidx.compose.ui.graphics.drawscope.DrawScope
import androidx.compose.ui.graphics.drawscope.Stroke
import com.aliothmoon.maafw.calibration.CalibrationIconKind
import kotlin.math.PI
import kotlin.math.cos
import kotlin.math.sin

/**
 * 列表项与当前键位标题使用的紧凑语义矢量图标（与左侧画布覆盖层共用同一套几何轮廓）。
 */
@Composable
fun CalibrationGlyphIcon(
    icon: CalibrationIconKind,
    tint: Color,
    modifier: Modifier = Modifier,
) {
    Canvas(modifier = modifier) {
        val radius = size.minDimension * 0.44f
        val strokeWidth = (size.minDimension * 0.105f).coerceIn(1.5f, 2.5f)
        drawCalibrationGlyphSinglePass(
            icon = icon,
            center = center,
            r = radius,
            color = tint,
            strokeWidth = strokeWidth,
        )
    }
}

/**
 * 画布覆盖层专用双层高对比度语义图标：先画暗色阴影外框，再叠亮色半透明前景，
 * 确保在亮天空、海面与暗阴影背景下都清晰可辨且不遮挡中心准星。
 */
fun DrawScope.drawCalibrationGlyph(
    icon: CalibrationIconKind,
    center: Offset,
    radius: Float,
    shadowColor: Color,
    foregroundColor: Color,
    strokeWidth: Float,
) {
    if (radius < 4f) return
    val shadowStroke = strokeWidth + (radius * 0.08f).coerceIn(2.2f, 4.2f)
    drawCalibrationGlyphSinglePass(
        icon = icon,
        center = center,
        r = radius,
        color = shadowColor,
        strokeWidth = shadowStroke,
    )
    drawCalibrationGlyphSinglePass(
        icon = icon,
        center = center,
        r = radius,
        color = foregroundColor,
        strokeWidth = strokeWidth,
    )
}

private fun DrawScope.drawCalibrationGlyphSinglePass(
    icon: CalibrationIconKind,
    center: Offset,
    r: Float,
    color: Color,
    strokeWidth: Float,
) {
    val cx = center.x
    val cy = center.y
    val stroke = Stroke(width = strokeWidth, cap = StrokeCap.Round, join = StrokeJoin.Round)
    val dotRadius = (strokeWidth * 0.72f).coerceAtLeast(1.6f)

    fun pt(nx: Float, ny: Float) = Offset(cx + nx * r, cy + ny * r)

    fun strokePath(build: Path.() -> Unit) {
        val path = Path().apply(build)
        drawPath(path = path, color = color, style = stroke)
    }

    when (icon) {
        CalibrationIconKind.FISHING_CAST -> {
            // 弧形鱼竿 + 垂线 + 鱼钩
            strokePath {
                moveTo(cx - 0.66f * r, cy + 0.62f * r)
                quadraticTo(cx - 0.24f * r, cy - 0.56f * r, cx + 0.44f * r, cy - 0.56f * r)
                lineTo(cx + 0.44f * r, cy + 0.34f * r)
                cubicTo(
                    cx + 0.44f * r,
                    cy + 0.68f * r,
                    cx + 0.02f * r,
                    cy + 0.68f * r,
                    cx + 0.04f * r,
                    cy + 0.32f * r,
                )
            }
            // 鱼钩倒刺与浮漂圆点
            drawLine(color, pt(0.04f, 0.32f), pt(0.18f, 0.40f), strokeWidth, StrokeCap.Round)
            drawCircle(color, radius = dotRadius * 1.15f, center = pt(0.44f, -0.14f))
        }

        CalibrationIconKind.FISHING_ROD_SLOT -> {
            // 轮盘扇形外弧 + 居中钓钩
            drawArc(
                color = color,
                startAngle = -145f,
                sweepAngle = 110f,
                useCenter = false,
                topLeft = Offset(cx - 0.84f * r, cy - 0.84f * r),
                size = Size(1.68f * r, 1.68f * r),
                style = stroke,
            )
            strokePath {
                moveTo(cx + 0.24f * r, cy - 0.34f * r)
                lineTo(cx + 0.24f * r, cy + 0.36f * r)
                cubicTo(
                    cx + 0.24f * r,
                    cy + 0.72f * r,
                    cx - 0.30f * r,
                    cy + 0.72f * r,
                    cx - 0.28f * r,
                    cy + 0.30f * r,
                )
            }
            drawCircle(color, radius = dotRadius, center = pt(0.24f, -0.44f))
        }

        CalibrationIconKind.FISHING_BITE -> {
            // 感叹号 + 两侧水波弧
            drawLine(color, pt(0f, -0.68f), pt(0f, 0.14f), strokeWidth * 1.15f, StrokeCap.Round)
            drawCircle(color, radius = dotRadius * 1.25f, center = pt(0f, 0.54f))
            drawArc(
                color = color,
                startAngle = -40f,
                sweepAngle = 80f,
                useCenter = false,
                topLeft = Offset(cx - 0.82f * r, cy - 0.62f * r),
                size = Size(1.64f * r, 1.24f * r),
                style = stroke,
            )
            drawArc(
                color = color,
                startAngle = 140f,
                sweepAngle = 80f,
                useCenter = false,
                topLeft = Offset(cx - 0.82f * r, cy - 0.62f * r),
                size = Size(1.64f * r, 1.24f * r),
                style = stroke,
            )
        }

        CalibrationIconKind.FISHING_TENSION -> {
            // 顶部警戒线 + 锯齿张力折线
            drawLine(color, pt(-0.74f, -0.48f), pt(0.74f, -0.48f), strokeWidth * 0.85f, StrokeCap.Round)
            strokePath {
                moveTo(cx - 0.76f * r, cy + 0.36f * r)
                lineTo(cx - 0.34f * r, cy - 0.14f * r)
                lineTo(cx - 0.04f * r, cy + 0.22f * r)
                lineTo(cx + 0.36f * r, cy - 0.34f * r)
                lineTo(cx + 0.76f * r, cy + 0.28f * r)
            }
        }

        CalibrationIconKind.FISH_DETECT -> {
            // 鱼影轮廓 + 尾鳍 + 鱼眼
            strokePath {
                moveTo(cx - 0.74f * r, cy)
                quadraticTo(cx - 0.20f * r, cy - 0.58f * r, cx + 0.36f * r, cy)
                quadraticTo(cx - 0.20f * r, cy + 0.58f * r, cx - 0.74f * r, cy)
                moveTo(cx + 0.34f * r, cy)
                lineTo(cx + 0.76f * r, cy - 0.40f * r)
                lineTo(cx + 0.76f * r, cy + 0.40f * r)
                close()
            }
            drawCircle(color, radius = dotRadius, center = pt(-0.34f, -0.06f))
        }

        CalibrationIconKind.FISH_BASKET -> {
            // 提手 + 鱼篓梯形筐体
            drawArc(
                color = color,
                startAngle = 180f,
                sweepAngle = 180f,
                useCenter = false,
                topLeft = Offset(cx - 0.42f * r, cy - 0.76f * r),
                size = Size(0.84f * r, 0.70f * r),
                style = stroke,
            )
            strokePath {
                moveTo(cx - 0.68f * r, cy - 0.24f * r)
                lineTo(cx + 0.68f * r, cy - 0.24f * r)
                lineTo(cx + 0.50f * r, cy + 0.66f * r)
                lineTo(cx - 0.50f * r, cy + 0.66f * r)
                close()
            }
            drawLine(color, pt(-0.56f, 0.22f), pt(0.56f, 0.22f), strokeWidth * 0.85f, StrokeCap.Round)
        }

        CalibrationIconKind.FOOD_EAT -> {
            // 左侧餐叉 + 右侧餐勺，避开正中心准星
            drawLine(color, pt(-0.36f, -0.66f), pt(-0.36f, 0.68f), strokeWidth, StrokeCap.Round)
            strokePath {
                moveTo(cx - 0.56f * r, cy - 0.66f * r)
                lineTo(cx - 0.56f * r, cy - 0.16f * r)
                quadraticTo(cx - 0.36f * r, cy + 0.04f * r, cx - 0.16f * r, cy - 0.16f * r)
                lineTo(cx - 0.16f * r, cy - 0.66f * r)
            }
            drawLine(color, pt(0.36f, -0.04f), pt(0.36f, 0.68f), strokeWidth, StrokeCap.Round)
            drawOval(
                color = color,
                topLeft = Offset(cx + 0.16f * r, cy - 0.68f * r),
                size = Size(0.40f * r, 0.64f * r),
                style = stroke,
            )
        }

        CalibrationIconKind.STAMINA_ALERT -> {
            // 闪电体力/饥饿警示标
            strokePath {
                moveTo(cx + 0.14f * r, cy - 0.76f * r)
                lineTo(cx - 0.44f * r, cy + 0.06f * r)
                lineTo(cx + 0.04f * r, cy + 0.06f * r)
                lineTo(cx - 0.16f * r, cy + 0.76f * r)
                lineTo(cx + 0.46f * r, cy - 0.08f * r)
                lineTo(cx - 0.02f * r, cy - 0.08f * r)
                close()
            }
        }

        CalibrationIconKind.TOOL_WHEEL -> {
            // 6 辐工具轮盘（中心留空）
            drawCircle(color, radius = 0.76f * r, center = center, style = stroke)
            drawCircle(color, radius = 0.28f * r, center = center, style = stroke)
            for (i in 0 until 6) {
                val rad = (i * 60.0) * PI / 180.0
                val c = cos(rad).toFloat()
                val s = sin(rad).toFloat()
                drawLine(
                    color = color,
                    start = Offset(cx + c * 0.28f * r, cy + s * 0.28f * r),
                    end = Offset(cx + c * 0.76f * r, cy + s * 0.76f * r),
                    strokeWidth = strokeWidth * 0.85f,
                    cap = StrokeCap.Round,
                )
            }
        }

        CalibrationIconKind.JOYSTICK -> {
            // 中心摇杆帽环 + 四向箭头（中心留空）
            drawCircle(color, radius = 0.34f * r, center = center, style = stroke)
            val d = 0.74f
            val w = 0.18f
            val inner = 0.54f
            // 上/下/左/右箭头
            strokePath {
                moveTo(cx - w * r, cy - inner * r); lineTo(cx, cy - d * r); lineTo(cx + w * r, cy - inner * r)
                moveTo(cx - w * r, cy + inner * r); lineTo(cx, cy + d * r); lineTo(cx + w * r, cy + inner * r)
                moveTo(cx - inner * r, cy - w * r); lineTo(cx - d * r, cy); lineTo(cx - inner * r, cy + w * r)
                moveTo(cx + inner * r, cy - w * r); lineTo(cx + d * r, cy); lineTo(cx + inner * r, cy + w * r)
            }
        }

        CalibrationIconKind.CAMERA_ORBIT -> {
            // 视角旋转弧 + 左右/上下箭头
            drawArc(
                color = color,
                startAngle = -55f,
                sweepAngle = 110f,
                useCenter = false,
                topLeft = Offset(cx - 0.68f * r, cy - 0.68f * r),
                size = Size(1.36f * r, 1.36f * r),
                style = stroke,
            )
            drawArc(
                color = color,
                startAngle = 125f,
                sweepAngle = 110f,
                useCenter = false,
                topLeft = Offset(cx - 0.68f * r, cy - 0.68f * r),
                size = Size(1.36f * r, 1.36f * r),
                style = stroke,
            )
            drawCircle(color, radius = 0.24f * r, center = center, style = stroke)
            strokePath {
                moveTo(cx + 0.30f * r, cy - 0.74f * r); lineTo(cx + 0.44f * r, cy - 0.54f * r); lineTo(cx + 0.22f * r, cy - 0.48f * r)
                moveTo(cx - 0.30f * r, cy + 0.74f * r); lineTo(cx - 0.44f * r, cy + 0.54f * r); lineTo(cx - 0.22f * r, cy + 0.48f * r)
            }
        }

        CalibrationIconKind.INTERACT -> {
            // 点击/拾取菱形星芒 + 外扩手势弧
            strokePath {
                moveTo(cx, cy - 0.72f * r)
                quadraticTo(cx + 0.14f * r, cy - 0.14f * r, cx + 0.72f * r, cy)
                quadraticTo(cx + 0.14f * r, cy + 0.14f * r, cx, cy + 0.72f * r)
                quadraticTo(cx - 0.14f * r, cy + 0.14f * r, cx - 0.72f * r, cy)
                quadraticTo(cx - 0.14f * r, cy - 0.14f * r, cx, cy - 0.72f * r)
                close()
            }
        }

        CalibrationIconKind.JUMP -> {
            // 向上跃起箭头 + 底部地面起跳弧
            strokePath {
                moveTo(cx - 0.46f * r, cy - 0.10f * r)
                lineTo(cx, cy - 0.66f * r)
                lineTo(cx + 0.46f * r, cy - 0.10f * r)
            }
            drawLine(color, pt(0f, -0.60f), pt(0f, 0.34f), strokeWidth, StrokeCap.Round)
            drawArc(
                color = color,
                startAngle = 200f,
                sweepAngle = 140f,
                useCenter = false,
                topLeft = Offset(cx - 0.68f * r, cy + 0.32f * r),
                size = Size(1.36f * r, 0.56f * r),
                style = stroke,
            )
        }

        CalibrationIconKind.SPRINT -> {
            // 双重前冲箭头 + 速度线
            strokePath {
                moveTo(cx - 0.10f * r, cy - 0.56f * r)
                lineTo(cx + 0.42f * r, cy)
                lineTo(cx - 0.10f * r, cy + 0.56f * r)
                moveTo(cx + 0.26f * r, cy - 0.56f * r)
                lineTo(cx + 0.76f * r, cy)
                lineTo(cx + 0.26f * r, cy + 0.56f * r)
            }
            drawLine(color, pt(-0.74f, -0.26f), pt(-0.28f, -0.26f), strokeWidth, StrokeCap.Round)
            drawLine(color, pt(-0.62f, 0.26f), pt(-0.20f, 0.26f), strokeWidth, StrokeCap.Round)
        }

        CalibrationIconKind.PHONE -> {
            // 手机外框 + 听筒 + 底部主页条
            val w = 0.96f * r
            val h = 1.44f * r
            drawRoundRect(
                color = color,
                topLeft = Offset(cx - w * 0.5f, cy - h * 0.5f),
                size = Size(w, h),
                cornerRadius = CornerRadius(0.18f * r, 0.18f * r),
                style = stroke,
            )
            drawLine(color, pt(-0.18f, -0.48f), pt(0.18f, -0.48f), strokeWidth * 0.85f, StrokeCap.Round)
            drawLine(color, pt(-0.20f, 0.50f), pt(0.20f, 0.50f), strokeWidth * 0.85f, StrokeCap.Round)
        }

        CalibrationIconKind.PHONE_DOCK -> {
            // 底部快捷栏胶囊 + 3 应用图标点
            drawRoundRect(
                color = color,
                topLeft = Offset(cx - 0.80f * r, cy - 0.34f * r),
                size = Size(1.60f * r, 0.68f * r),
                cornerRadius = CornerRadius(0.26f * r, 0.26f * r),
                style = stroke,
            )
            drawCircle(color, radius = dotRadius * 1.15f, center = pt(-0.44f, 0f))
            drawCircle(color, radius = dotRadius * 1.15f, center = pt(0f, 0f))
            drawCircle(color, radius = dotRadius * 1.15f, center = pt(0.44f, 0f))
        }

        CalibrationIconKind.PHONE_APPS -> {
            // 2x2 应用宫格（避开中心）
            val cell = 0.46f * r
            val gap = 0.12f * r
            val cr = CornerRadius(0.12f * r, 0.12f * r)
            val offsets = listOf(
                Offset(cx - cell - gap, cy - cell - gap),
                Offset(cx + gap, cy - cell - gap),
                Offset(cx - cell - gap, cy + gap),
                Offset(cx + gap, cy + gap),
            )
            offsets.forEach { topLeft ->
                drawRoundRect(color = color, topLeft = topLeft, size = Size(cell, cell), cornerRadius = cr, style = stroke)
            }
        }

        CalibrationIconKind.CLOSE -> {
            drawLine(color, pt(-0.56f, -0.56f), pt(0.56f, 0.56f), strokeWidth * 1.1f, StrokeCap.Round)
            drawLine(color, pt(0.56f, -0.56f), pt(-0.56f, 0.56f), strokeWidth * 1.1f, StrokeCap.Round)
        }

        CalibrationIconKind.CANCEL_DISMISS -> {
            drawCircle(color, radius = 0.68f * r, center = center, style = stroke)
            drawLine(color, pt(-0.46f, -0.46f), pt(0.46f, 0.46f), strokeWidth, StrokeCap.Round)
        }

        CalibrationIconKind.PLAY_START -> {
            strokePath {
                moveTo(cx - 0.38f * r, cy - 0.58f * r)
                lineTo(cx + 0.64f * r, cy)
                lineTo(cx - 0.38f * r, cy + 0.58f * r)
                close()
            }
        }

        CalibrationIconKind.REWARD -> {
            // 礼盒 + 丝带 + 蝴蝶结
            drawRoundRect(
                color = color,
                topLeft = Offset(cx - 0.62f * r, cy - 0.14f * r),
                size = Size(1.24f * r, 0.80f * r),
                cornerRadius = CornerRadius(0.12f * r, 0.12f * r),
                style = stroke,
            )
            drawLine(color, pt(-0.72f, -0.14f), pt(0.72f, -0.14f), strokeWidth, StrokeCap.Round)
            drawLine(color, pt(0f, -0.14f), pt(0f, 0.66f), strokeWidth, StrokeCap.Round)
            strokePath {
                moveTo(cx, cy - 0.14f * r)
                cubicTo(cx - 0.52f * r, cy - 0.24f * r, cx - 0.44f * r, cy - 0.74f * r, cx, cy - 0.40f * r)
                cubicTo(cx + 0.44f * r, cy - 0.74f * r, cx + 0.52f * r, cy - 0.24f * r, cx, cy - 0.14f * r)
            }
        }

        CalibrationIconKind.DIALOGUE_NEXT -> {
            // 对话继续三角箭头 + 气泡底边
            drawRoundRect(
                color = color,
                topLeft = Offset(cx - 0.72f * r, cy - 0.58f * r),
                size = Size(1.44f * r, 0.90f * r),
                cornerRadius = CornerRadius(0.24f * r, 0.24f * r),
                style = stroke,
            )
            strokePath {
                moveTo(cx - 0.22f * r, cy + 0.48f * r)
                lineTo(cx, cy + 0.72f * r)
                lineTo(cx + 0.22f * r, cy + 0.48f * r)
            }
        }

        CalibrationIconKind.DIALOGUE_BUBBLE -> {
            strokePath {
                val rect = Rect(cx - 0.72f * r, cy - 0.60f * r, cx + 0.72f * r, cy + 0.34f * r)
                moveTo(rect.left + 0.24f * r, rect.top)
                lineTo(rect.right - 0.24f * r, rect.top)
                quadraticTo(rect.right, rect.top, rect.right, rect.top + 0.24f * r)
                lineTo(rect.right, rect.bottom - 0.24f * r)
                quadraticTo(rect.right, rect.bottom, rect.right - 0.24f * r, rect.bottom)
                lineTo(cx - 0.12f * r, rect.bottom)
                lineTo(cx - 0.48f * r, cy + 0.68f * r)
                lineTo(cx - 0.40f * r, rect.bottom)
                lineTo(rect.left + 0.24f * r, rect.bottom)
                quadraticTo(rect.left, rect.bottom, rect.left, rect.bottom - 0.24f * r)
                lineTo(rect.left, rect.top + 0.24f * r)
                quadraticTo(rect.left, rect.top, rect.left + 0.24f * r, rect.top)
                close()
            }
        }

        CalibrationIconKind.DIALOGUE_WAIT -> {
            drawCircle(color, radius = dotRadius * 1.45f, center = pt(-0.52f, 0f))
            drawCircle(color, radius = dotRadius * 1.45f, center = pt(0f, 0f))
            drawCircle(color, radius = dotRadius * 1.45f, center = pt(0.52f, 0f))
        }

        CalibrationIconKind.DIALOGUE_TEXT -> {
            drawRoundRect(
                color = color,
                topLeft = Offset(cx - 0.76f * r, cy - 0.56f * r),
                size = Size(1.52f * r, 1.12f * r),
                cornerRadius = CornerRadius(0.16f * r, 0.16f * r),
                style = stroke,
            )
            drawLine(color, pt(-0.48f, -0.22f), pt(0.48f, -0.22f), strokeWidth * 0.9f, StrokeCap.Round)
            drawLine(color, pt(-0.48f, 0.06f), pt(0.48f, 0.06f), strokeWidth * 0.9f, StrokeCap.Round)
            drawLine(color, pt(-0.48f, 0.34f), pt(0.14f, 0.34f), strokeWidth * 0.9f, StrokeCap.Round)
        }

        CalibrationIconKind.DIALOG_CHOICE -> {
            val ys = listOf(-0.42f, 0f, 0.42f)
            ys.forEach { ny ->
                drawCircle(color, radius = dotRadius, center = pt(-0.56f, ny))
                drawLine(color, pt(-0.28f, ny), pt(0.64f, ny), strokeWidth, StrokeCap.Round)
            }
        }

        CalibrationIconKind.DIALOG_MODAL -> {
            drawRoundRect(
                color = color,
                topLeft = Offset(cx - 0.74f * r, cy - 0.60f * r),
                size = Size(1.48f * r, 1.20f * r),
                cornerRadius = CornerRadius(0.18f * r, 0.18f * r),
                style = stroke,
            )
            drawLine(color, pt(-0.72f, -0.22f), pt(0.72f, -0.22f), strokeWidth * 0.85f, StrokeCap.Round)
            drawLine(color, pt(-0.46f, 0.32f), pt(-0.10f, 0.32f), strokeWidth, StrokeCap.Round)
            drawLine(color, pt(0.10f, 0.32f), pt(0.46f, 0.32f), strokeWidth, StrokeCap.Round)
        }

        CalibrationIconKind.TOAST_BANNER -> {
            drawRoundRect(
                color = color,
                topLeft = Offset(cx - 0.80f * r, cy - 0.36f * r),
                size = Size(1.60f * r, 0.72f * r),
                cornerRadius = CornerRadius(0.26f * r, 0.26f * r),
                style = stroke,
            )
            drawCircle(color, radius = dotRadius * 1.15f, center = pt(-0.46f, 0f))
            drawLine(color, pt(-0.16f, 0f), pt(0.54f, 0f), strokeWidth, StrokeCap.Round)
        }

        CalibrationIconKind.HUD_CLUSTER -> {
            drawRoundRect(
                color = color,
                topLeft = Offset(cx - 0.74f * r, cy - 0.56f * r),
                size = Size(0.84f * r, 0.44f * r),
                cornerRadius = CornerRadius(0.12f * r, 0.12f * r),
                style = stroke,
            )
            drawCircle(color, radius = 0.22f * r, center = pt(0.52f, -0.34f), style = stroke)
            drawRoundRect(
                color = color,
                topLeft = Offset(cx - 0.74f * r, cy + 0.10f * r),
                size = Size(1.48f * r, 0.44f * r),
                cornerRadius = CornerRadius(0.12f * r, 0.12f * r),
                style = stroke,
            )
        }

        CalibrationIconKind.GATHER_CATCH -> {
            // 叶片/捕虫采集轮廓
            strokePath {
                moveTo(cx - 0.58f * r, cy + 0.58f * r)
                cubicTo(cx - 0.62f * r, cy - 0.36f * r, cx + 0.04f * r, cy - 0.74f * r, cx + 0.64f * r, cy - 0.64f * r)
                cubicTo(cx + 0.74f * r, cy - 0.04f * r, cx + 0.36f * r, cy + 0.62f * r, cx - 0.58f * r, cy + 0.58f * r)
                close()
            }
            drawLine(color, pt(-0.62f, 0.62f), pt(0.28f, -0.28f), strokeWidth * 0.9f, StrokeCap.Round)
        }

        CalibrationIconKind.ITEM_TAG -> {
            strokePath {
                moveTo(cx - 0.64f * r, cy - 0.64f * r)
                lineTo(cx + 0.06f * r, cy - 0.64f * r)
                lineTo(cx + 0.70f * r, cy + 0.02f * r)
                lineTo(cx + 0.02f * r, cy + 0.70f * r)
                lineTo(cx - 0.64f * r, cy + 0.06f * r)
                close()
            }
            drawCircle(color, radius = dotRadius * 1.15f, center = pt(-0.28f, -0.28f))
        }

        CalibrationIconKind.SKIP_FAST -> {
            strokePath {
                moveTo(cx - 0.68f * r, cy - 0.48f * r)
                lineTo(cx - 0.06f * r, cy)
                lineTo(cx - 0.68f * r, cy + 0.48f * r)
                close()
                moveTo(cx + 0.06f * r, cy - 0.48f * r)
                lineTo(cx + 0.68f * r, cy)
                lineTo(cx + 0.06f * r, cy + 0.48f * r)
                close()
            }
        }

        CalibrationIconKind.RHYTHM_KEY_A -> {
            strokePath {
                moveTo(cx - 0.48f * r, cy + 0.58f * r)
                lineTo(cx, cy - 0.62f * r)
                lineTo(cx + 0.48f * r, cy + 0.58f * r)
            }
            drawLine(color, pt(-0.30f, 0.22f), pt(0.30f, 0.22f), strokeWidth, StrokeCap.Round)
        }

        CalibrationIconKind.RHYTHM_KEY_W -> {
            strokePath {
                moveTo(cx - 0.64f * r, cy - 0.54f * r)
                lineTo(cx - 0.34f * r, cy + 0.56f * r)
                lineTo(cx, cy - 0.14f * r)
                lineTo(cx + 0.34f * r, cy + 0.56f * r)
                lineTo(cx + 0.64f * r, cy - 0.54f * r)
            }
        }

        CalibrationIconKind.RHYTHM_KEY_D -> {
            strokePath {
                moveTo(cx - 0.42f * r, cy - 0.58f * r)
                lineTo(cx - 0.42f * r, cy + 0.58f * r)
                lineTo(cx - 0.02f * r, cy + 0.58f * r)
                cubicTo(cx + 0.58f * r, cy + 0.58f * r, cx + 0.58f * r, cy - 0.58f * r, cx - 0.02f * r, cy - 0.58f * r)
                close()
            }
        }

        CalibrationIconKind.RHYTHM_NOTE -> {
            // 双八分音符
            strokePath {
                moveTo(cx - 0.20f * r, cy + 0.44f * r)
                lineTo(cx - 0.20f * r, cy - 0.54f * r)
                lineTo(cx + 0.56f * r, cy - 0.68f * r)
                lineTo(cx + 0.56f * r, cy + 0.30f * r)
            }
            drawCircle(color, radius = 0.20f * r, center = pt(-0.40f, 0.46f), style = stroke)
            drawCircle(color, radius = 0.20f * r, center = pt(0.36f, 0.32f), style = stroke)
        }

        CalibrationIconKind.NAV_BEACON -> {
            // 寻路靶心罗盘
            drawCircle(color, radius = 0.72f * r, center = center, style = stroke)
            drawCircle(color, radius = 0.34f * r, center = center, style = stroke)
            drawLine(color, pt(0f, -0.84f), pt(0f, -0.52f), strokeWidth, StrokeCap.Round)
            drawLine(color, pt(0f, 0.52f), pt(0f, 0.84f), strokeWidth, StrokeCap.Round)
            drawLine(color, pt(-0.84f, 0f), pt(-0.52f, 0f), strokeWidth, StrokeCap.Round)
            drawLine(color, pt(0.52f, 0f), pt(0.84f, 0f), strokeWidth, StrokeCap.Round)
        }

        CalibrationIconKind.GENERIC_TARGET -> {
            drawCircle(color, radius = 0.68f * r, center = center, style = stroke)
            drawLine(color, pt(-0.82f, 0f), pt(-0.34f, 0f), strokeWidth, StrokeCap.Round)
            drawLine(color, pt(0.34f, 0f), pt(0.82f, 0f), strokeWidth, StrokeCap.Round)
            drawLine(color, pt(0f, -0.82f), pt(0f, -0.34f), strokeWidth, StrokeCap.Round)
            drawLine(color, pt(0f, 0.34f), pt(0f, 0.82f), strokeWidth, StrokeCap.Round)
        }
    }
}
