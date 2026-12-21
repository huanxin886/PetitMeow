package com.aliothmoon.maafw.ui.calibration

import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.gestures.calculateCentroid
import androidx.compose.foundation.gestures.calculatePan
import androidx.compose.foundation.gestures.calculateZoom
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.PathEffect
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.drawscope.DrawScope
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.input.pointer.positionChanged
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.CustomAccessibilityAction
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.customActions
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.IntSize
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.calibration.CalibrationIconKind
import com.aliothmoon.maafw.calibration.CalibrationOverlayShape
import com.aliothmoon.maafw.calibration.CalibrationVisualCatalog
import com.aliothmoon.maafw.calibration.PixelPoint
import com.aliothmoon.maafw.calibration.PixelRect
import com.aliothmoon.maafw.calibration.SafeInsetsPx
import com.aliothmoon.maafw.calibration.SlotKind
import com.aliothmoon.maafw.calibration.SlotVisualSpec
import java.util.Locale
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.min
import kotlin.math.roundToInt

private enum class DragTarget {
    NONE,
    PAN_CANVAS,
    POINT_CROSSHAIR,
    ROI_MOVE,
    ROI_TOP_LEFT,
    ROI_TOP_RIGHT,
    ROI_BOTTOM_LEFT,
    ROI_BOTTOM_RIGHT,
}

private val OverlayShadowColor = Color(0xCC090C10)
private val GlyphShadowColor = Color(0x9E090C10)
private val GlyphForegroundColor = Color(0xD9FFFFFF)
private val PointAccentColor = Color(0xF200E676)
private val PointFillColor = Color(0x1E00E676)
private val ReticleAccentColor = Color(0xF5E0FFF0)
private val RoiAccentColor = Color(0xFFFFB300)
private val RoiFillColor = Color(0x1DFFAB00)
private val SafeInsetsShadowColor = Color(0x88090C10)
private val SafeInsetsAccentColor = Color(0xBB29B6F6)

/**
 * 冻结帧交互画布：
 * - 双指捏合缩放（1x–6x）与平移
 * - 叠加高对比度双层描边（暗阴影外框 + 亮色半透明语义图标与按钮参考轮廓）与中心空心精准准星
 * - 支持隐藏覆盖层以便无遮挡检查原始画面；隐藏时单指仅平移，避免误碰已校坐标
 */
@Composable
fun CalibrationCanvas(
    bitmap: ImageBitmap,
    slotKind: SlotKind,
    visualSpec: SlotVisualSpec,
    previewDiameter720: Int,
    point: PixelPoint?,
    roi: PixelRect?,
    safeInsets: SafeInsetsPx,
    onPointChange: (PixelPoint) -> Unit,
    onRoiChange: (PixelRect) -> Unit,
    resetZoomToken: Int,
    modifier: Modifier = Modifier,
    overlayVisible: Boolean = true,
) {
    var viewSize by remember { mutableStateOf(IntSize.Zero) }
    var zoom by remember(resetZoomToken, bitmap) { mutableFloatStateOf(1f) }
    var pan by remember(resetZoomToken, bitmap) { mutableStateOf(Offset.Zero) }

    val latestSlotKind by rememberUpdatedState(slotKind)
    val latestVisualSpec by rememberUpdatedState(visualSpec)
    val latestPreviewDiameter by rememberUpdatedState(previewDiameter720)
    val latestSafeInsets by rememberUpdatedState(safeInsets)
    val latestPoint by rememberUpdatedState(point)
    val latestRoi by rememberUpdatedState(roi)
    val latestOverlayVisible by rememberUpdatedState(overlayVisible)
    val latestOnPointChange by rememberUpdatedState(onPointChange)
    val latestOnRoiChange by rememberUpdatedState(onRoiChange)

    val imgW = bitmap.width.coerceAtLeast(1)
    val imgH = bitmap.height.coerceAtLeast(1)

    fun fitParams(): Triple<Float, Float, Float> {
        if (viewSize.width <= 0 || viewSize.height <= 0) return Triple(1f, 0f, 0f)
        val baseScale = min(viewSize.width.toFloat() / imgW, viewSize.height.toFloat() / imgH)
        val totalScale = baseScale * zoom
        val drawW = imgW * totalScale
        val drawH = imgH * totalScale
        val originX = (viewSize.width - drawW) * 0.5f + pan.x
        val originY = (viewSize.height - drawH) * 0.5f + pan.y
        return Triple(totalScale, originX, originY)
    }

    val canvasDesc = stringResource(
        R.string.a11y_calibration_canvas_desc,
        latestSlotKind.name,
        String.format(Locale.ROOT, "%.1f", zoom),
    )
    val zoomInLabel = stringResource(R.string.a11y_canvas_zoom_in)
    val zoomOutLabel = stringResource(R.string.a11y_canvas_zoom_out)
    val resetViewLabel = stringResource(R.string.a11y_canvas_reset_view)

    Box(
        modifier = modifier
            .fillMaxSize()
            .background(Color(0xFF101216))
            .semantics {
                // U10：为非触控无障碍服务提供标定画布语义描述与缩放/重置快捷动作
                contentDescription = canvasDesc
                customActions = listOf(
                    CustomAccessibilityAction(zoomInLabel) {
                        zoom = (zoom * 1.25f).coerceIn(1f, 6f)
                        true
                    },
                    CustomAccessibilityAction(zoomOutLabel) {
                        zoom = (zoom / 1.25f).coerceIn(1f, 6f)
                        if (zoom <= 1.01f) pan = Offset.Zero
                        true
                    },
                    CustomAccessibilityAction(resetViewLabel) {
                        zoom = 1f
                        pan = Offset.Zero
                        true
                    },
                )
            }
            .onSizeChanged { viewSize = it }
            .pointerInput(bitmap) {
                awaitEachGesture {
                    val firstDown = awaitFirstDown(requireUnconsumed = false)
                    val (scale0, ox0, oy0) = fitParams()
                    val downPos = firstDown.position
                    val cornerHitRadiusPx = 48f

                    var target = if (!latestOverlayVisible) {
                        DragTarget.PAN_CANVAS
                    } else {
                        when (latestSlotKind) {
                            SlotKind.POINT -> {
                                val pt = latestPoint
                                if (pt != null) {
                                    val sx = ox0 + pt.x * scale0
                                    val sy = oy0 + pt.y * scale0
                                    val previewR = CalibrationVisualCatalog.previewRadiusOnCanvasPx(
                                        diameter720 = latestPreviewDiameter,
                                        frameWidth = imgW,
                                        frameHeight = imgH,
                                        insets = latestSafeInsets,
                                        canvasScale = scale0,
                                    )
                                    val hitPoint = when (latestVisualSpec.shape) {
                                        CalibrationOverlayShape.PILL -> {
                                            val hitHalfW = (previewR * 1.35f).coerceIn(52f, 150f)
                                            val hitHalfH = (previewR * 0.65f).coerceIn(44f, 100f)
                                            abs(downPos.x - sx) <= hitHalfW && abs(downPos.y - sy) <= hitHalfH
                                        }

                                        else -> {
                                            val hitR = previewR.coerceIn(48f, 128f)
                                            hypot(downPos.x - sx, downPos.y - sy) <= hitR
                                        }
                                    }
                                    if (hitPoint) DragTarget.POINT_CROSSHAIR else DragTarget.PAN_CANVAS
                                } else {
                                    DragTarget.POINT_CROSSHAIR
                                }
                            }

                            SlotKind.ROI -> {
                                val r = latestRoi
                                if (r != null) {
                                    val x1 = ox0 + r.x * scale0
                                    val y1 = oy0 + r.y * scale0
                                    val x2 = ox0 + (r.x + r.w) * scale0
                                    val y2 = oy0 + (r.y + r.h) * scale0
                                    when {
                                        hypot(downPos.x - x1, downPos.y - y1) <= cornerHitRadiusPx -> DragTarget.ROI_TOP_LEFT
                                        hypot(downPos.x - x2, downPos.y - y1) <= cornerHitRadiusPx -> DragTarget.ROI_TOP_RIGHT
                                        hypot(downPos.x - x1, downPos.y - y2) <= cornerHitRadiusPx -> DragTarget.ROI_BOTTOM_LEFT
                                        hypot(downPos.x - x2, downPos.y - y2) <= cornerHitRadiusPx -> DragTarget.ROI_BOTTOM_RIGHT
                                        downPos.x in x1..x2 && downPos.y in y1..y2 -> DragTarget.ROI_MOVE
                                        else -> DragTarget.PAN_CANVAS
                                    }
                                } else {
                                    DragTarget.PAN_CANVAS
                                }
                            }
                        }
                    }

                    var moved = false
                    var lastSinglePos = downPos
                    var workingRoi = latestRoi

                    while (true) {
                        val event = awaitPointerEvent()
                        val pressed = event.changes.filter { it.pressed }
                        if (pressed.isEmpty()) {
                            // 仅在覆盖层可见时，轻点画布空白处直接落点
                            if (!moved && latestOverlayVisible && latestSlotKind == SlotKind.POINT && target == DragTarget.PAN_CANVAS) {
                                val (sc, ox, oy) = fitParams()
                                val ix = ((downPos.x - ox) / sc).roundToInt().coerceIn(0, imgW)
                                val iy = ((downPos.y - oy) / sc).roundToInt().coerceIn(0, imgH)
                                latestOnPointChange(PixelPoint(ix, iy))
                            }
                            break
                        }

                        if (pressed.size >= 2) {
                            moved = true
                            target = DragTarget.PAN_CANVAS
                            val zoomDelta = event.calculateZoom()
                            val panDelta = event.calculatePan()
                            val centroid = event.calculateCentroid(useCurrent = false)
                            val oldZoom = zoom
                            val newZoom = (oldZoom * zoomDelta).coerceIn(1f, 6f)
                            val factor = newZoom / oldZoom
                            val center = Offset(viewSize.width * 0.5f, viewSize.height * 0.5f)
                            val rel = centroid - center - pan
                            pan = pan + panDelta - rel * (factor - 1f)
                            zoom = newZoom
                            pressed.forEach { if (it.positionChanged()) it.consume() }
                            continue
                        }

                        val change = pressed.first()
                        val delta = change.position - lastSinglePos
                        if (hypot(delta.x, delta.y) > 2f) {
                            moved = true
                        }
                        lastSinglePos = change.position
                        if (!change.positionChanged()) continue
                        val (sc, ox, oy) = fitParams()
                        val invScale = if (sc > 0f) 1f / sc else 1f

                        when (target) {
                            DragTarget.PAN_CANVAS -> {
                                pan = Offset(pan.x + delta.x, pan.y + delta.y)
                            }

                            DragTarget.POINT_CROSSHAIR -> {
                                val ix = ((change.position.x - ox) * invScale).roundToInt().coerceIn(0, imgW)
                                val iy = ((change.position.y - oy) * invScale).roundToInt().coerceIn(0, imgH)
                                latestOnPointChange(PixelPoint(ix, iy))
                            }

                            DragTarget.ROI_MOVE -> {
                                val cur = workingRoi ?: continue
                                val dx = (delta.x * invScale).roundToInt()
                                val dy = (delta.y * invScale).roundToInt()
                                val nx = (cur.x + dx).coerceIn(0, (imgW - cur.w).coerceAtLeast(0))
                                val ny = (cur.y + dy).coerceIn(0, (imgH - cur.h).coerceAtLeast(0))
                                val updated = cur.copy(x = nx, y = ny)
                                workingRoi = updated
                                latestOnRoiChange(updated)
                            }

                            DragTarget.ROI_TOP_LEFT,
                            DragTarget.ROI_TOP_RIGHT,
                            DragTarget.ROI_BOTTOM_LEFT,
                            DragTarget.ROI_BOTTOM_RIGHT -> {
                                val cur = workingRoi ?: continue
                                val ix = ((change.position.x - ox) * invScale).roundToInt().coerceIn(0, imgW)
                                val iy = ((change.position.y - oy) * invScale).roundToInt().coerceIn(0, imgH)
                                val x1 = cur.x
                                val y1 = cur.y
                                val x2 = cur.x + cur.w
                                val y2 = cur.y + cur.h
                                val minEdge = 4
                                val updated = when (target) {
                                    DragTarget.ROI_TOP_LEFT -> {
                                        val nx1 = ix.coerceIn(0, (x2 - minEdge).coerceAtLeast(0))
                                        val ny1 = iy.coerceIn(0, (y2 - minEdge).coerceAtLeast(0))
                                        PixelRect(nx1, ny1, x2 - nx1, y2 - ny1)
                                    }

                                    DragTarget.ROI_TOP_RIGHT -> {
                                        val nx2 = ix.coerceIn((x1 + minEdge).coerceAtMost(imgW), imgW)
                                        val ny1 = iy.coerceIn(0, (y2 - minEdge).coerceAtLeast(0))
                                        PixelRect(x1, ny1, nx2 - x1, y2 - ny1)
                                    }

                                    DragTarget.ROI_BOTTOM_LEFT -> {
                                        val nx1 = ix.coerceIn(0, (x2 - minEdge).coerceAtLeast(0))
                                        val ny2 = iy.coerceIn((y1 + minEdge).coerceAtMost(imgH), imgH)
                                        PixelRect(nx1, y1, x2 - nx1, ny2 - y1)
                                    }

                                    DragTarget.ROI_BOTTOM_RIGHT -> {
                                        val nx2 = ix.coerceIn((x1 + minEdge).coerceAtMost(imgW), imgW)
                                        val ny2 = iy.coerceIn((y1 + minEdge).coerceAtMost(imgH), imgH)
                                        PixelRect(x1, y1, nx2 - x1, ny2 - y1)
                                    }
                                }
                                workingRoi = updated
                                latestOnRoiChange(updated)
                            }

                            DragTarget.NONE -> Unit
                        }
                        change.consume()
                    }
                }
            },
    ) {
        Canvas(modifier = Modifier.fillMaxSize()) {
            val (sc, ox, oy) = fitParams()
            val dstW = (imgW * sc).roundToInt().coerceAtLeast(1)
            val dstH = (imgH * sc).roundToInt().coerceAtLeast(1)
            drawImage(
                image = bitmap,
                dstOffset = IntOffset(ox.roundToInt(), oy.roundToInt()),
                dstSize = IntSize(dstW, dstH),
            )

            if (!overlayVisible) return@Canvas

            // 安全区参考虚框（若存在非零安全区）
            if (safeInsets.left > 0 || safeInsets.top > 0 || safeInsets.right > 0 || safeInsets.bottom > 0) {
                val sl = ox + safeInsets.left * sc
                val st = oy + safeInsets.top * sc
                val sw = (imgW - safeInsets.left - safeInsets.right).coerceAtLeast(1) * sc
                val sh = (imgH - safeInsets.top - safeInsets.bottom).coerceAtLeast(1) * sc
                val dash = PathEffect.dashPathEffect(floatArrayOf(12f, 8f))
                drawRect(
                    color = SafeInsetsShadowColor,
                    topLeft = Offset(sl, st),
                    size = Size(sw, sh),
                    style = Stroke(width = 4f, pathEffect = dash),
                )
                drawRect(
                    color = SafeInsetsAccentColor,
                    topLeft = Offset(sl, st),
                    size = Size(sw, sh),
                    style = Stroke(width = 2f, pathEffect = dash),
                )
            }

            when (slotKind) {
                SlotKind.POINT -> {
                    val pt = point ?: return@Canvas
                    val sx = ox + pt.x * sc
                    val sy = oy + pt.y * sc
                    val screenRadius = CalibrationVisualCatalog.previewRadiusOnCanvasPx(
                        diameter720 = previewDiameter720,
                        frameWidth = imgW,
                        frameHeight = imgH,
                        insets = safeInsets,
                        canvasScale = sc,
                    ).coerceAtLeast(10f)
                    drawPointOverlay(
                        center = Offset(sx, sy),
                        radius = screenRadius,
                        visualSpec = visualSpec,
                    )
                }

                SlotKind.ROI -> {
                    val r = roi ?: return@Canvas
                    val x1 = ox + r.x * sc
                    val y1 = oy + r.y * sc
                    val rw = r.w * sc
                    val rh = r.h * sc
                    drawRoiOverlay(
                        x1 = x1,
                        y1 = y1,
                        rw = rw,
                        rh = rh,
                        visualSpec = visualSpec,
                    )
                }
            }
        }
    }
}

private fun DrawScope.drawPointOverlay(
    center: Offset,
    radius: Float,
    visualSpec: SlotVisualSpec,
) {
    val sx = center.x
    val sy = center.y
    val tickLen = (radius * 0.16f).coerceIn(6f, 12f)

    when (visualSpec.shape) {
        CalibrationOverlayShape.PILL -> {
            val halfH = (radius * 0.60f).coerceAtLeast(12f)
            val halfW = (radius * 1.32f).coerceAtLeast(24f)
            val topLeft = Offset(sx - halfW, sy - halfH)
            val boxSize = Size(halfW * 2f, halfH * 2f)
            val corner = CornerRadius(halfH, halfH)
            drawRoundRect(color = PointFillColor, topLeft = topLeft, size = boxSize, cornerRadius = corner)
            drawRoundRect(color = OverlayShadowColor, topLeft = topLeft, size = boxSize, cornerRadius = corner, style = Stroke(width = 5.5f))
            drawRoundRect(color = PointAccentColor, topLeft = topLeft, size = boxSize, cornerRadius = corner, style = Stroke(width = 2.4f))

            drawDoubleLine(Offset(sx - halfW - tickLen, sy), Offset(sx - halfW, sy), PointAccentColor, 2.2f)
            drawDoubleLine(Offset(sx + halfW, sy), Offset(sx + halfW + tickLen, sy), PointAccentColor, 2.2f)
            drawDoubleLine(Offset(sx, sy - halfH - tickLen), Offset(sx, sy - halfH), PointAccentColor, 2.2f)
            drawDoubleLine(Offset(sx, sy + halfH), Offset(sx, sy + halfH + tickLen), PointAccentColor, 2.2f)

            val glyphR = (halfH * 0.66f).coerceIn(8f, 52f)
            drawCalibrationGlyph(
                icon = visualSpec.icon,
                center = center,
                radius = glyphR,
                shadowColor = GlyphShadowColor,
                foregroundColor = GlyphForegroundColor,
                strokeWidth = (glyphR * 0.11f).coerceIn(1.8f, 3.4f),
            )
        }

        CalibrationOverlayShape.CIRCLE,
        CalibrationOverlayShape.RECT -> {
            drawCircle(color = PointFillColor, radius = radius, center = center)
            drawCircle(color = OverlayShadowColor, radius = radius, center = center, style = Stroke(width = 5.5f))
            drawCircle(color = PointAccentColor, radius = radius, center = center, style = Stroke(width = 2.4f))

            // 摇杆额外绘制内圈虚线参考环，便于同时对齐底盘外沿与中心摇杆帽
            if (visualSpec.icon == CalibrationIconKind.JOYSTICK && radius >= 24f) {
                val dash = PathEffect.dashPathEffect(floatArrayOf(8f, 6f))
                val innerR = radius * 0.44f
                drawCircle(color = OverlayShadowColor, radius = innerR, center = center, style = Stroke(width = 3.5f, pathEffect = dash))
                drawCircle(color = PointAccentColor.copy(alpha = 0.72f), radius = innerR, center = center, style = Stroke(width = 1.6f, pathEffect = dash))
            }

            // 外缘四向对齐刻度线
            drawDoubleLine(Offset(sx - radius - tickLen, sy), Offset(sx - radius, sy), PointAccentColor, 2.2f)
            drawDoubleLine(Offset(sx + radius, sy), Offset(sx + radius + tickLen, sy), PointAccentColor, 2.2f)
            drawDoubleLine(Offset(sx, sy - radius - tickLen), Offset(sx, sy - radius), PointAccentColor, 2.2f)
            drawDoubleLine(Offset(sx, sy + radius), Offset(sx, sy + radius + tickLen), PointAccentColor, 2.2f)

            val glyphR = (radius * 0.50f).coerceIn(8f, 64f)
            drawCalibrationGlyph(
                icon = visualSpec.icon,
                center = center,
                radius = glyphR,
                shadowColor = GlyphShadowColor,
                foregroundColor = GlyphForegroundColor,
                strokeWidth = (glyphR * 0.11f).coerceIn(1.8f, 3.6f),
            )
        }
    }

    // 中心空心精准准星（最后绘制，确保图标与轮廓绝不遮挡精确中心点）
    val gap = 5.5f
    val armEnd = (radius * 0.44f).coerceIn(16f, 32f)
    drawPrecisionReticle(center = center, gap = gap, armEnd = armEnd, accentColor = ReticleAccentColor)
}

private fun DrawScope.drawRoiOverlay(
    x1: Float,
    y1: Float,
    rw: Float,
    rh: Float,
    visualSpec: SlotVisualSpec,
) {
    val x2 = x1 + rw
    val y2 = y1 + rh
    val topLeft = Offset(x1, y1)
    val boxSize = Size(rw, rh)

    drawRect(color = RoiFillColor, topLeft = topLeft, size = boxSize)
    drawRect(color = OverlayShadowColor, topLeft = topLeft, size = boxSize, style = Stroke(width = 5.5f))
    drawRect(color = RoiAccentColor, topLeft = topLeft, size = boxSize, style = Stroke(width = 2.5f))

    // 居中虚线对齐辅助线与空心中心准星
    val cx = x1 + rw * 0.5f
    val cy = y1 + rh * 0.5f
    if (rw >= 52f && rh >= 52f) {
        val guideDash = PathEffect.dashPathEffect(floatArrayOf(8f, 8f))
        drawLine(
            color = RoiAccentColor.copy(alpha = 0.45f),
            start = Offset(x1 + 8f, cy),
            end = Offset(x2 - 8f, cy),
            strokeWidth = 1.4f,
            pathEffect = guideDash,
        )
        drawLine(
            color = RoiAccentColor.copy(alpha = 0.45f),
            start = Offset(cx, y1 + 8f),
            end = Offset(cx, y2 - 8f),
            strokeWidth = 1.4f,
            pathEffect = guideDash,
        )
        drawPrecisionReticle(
            center = Offset(cx, cy),
            gap = 4.5f,
            armEnd = 13f,
            accentColor = RoiAccentColor,
        )
    }

    // 语义图标水印：大框贴左上内角避让中心内容，中小框柔和居中缩放
    val minSide = min(rw, rh)
    if (rw >= 112f && rh >= 72f) {
        val badgeR = 16f
        val iconCenter = Offset(x1 + 26f, y1 + 26f)
        drawCircle(color = Color(0x88090C10), radius = badgeR + 4f, center = iconCenter)
        drawCalibrationGlyph(
            icon = visualSpec.icon,
            center = iconCenter,
            radius = badgeR * 0.78f,
            shadowColor = GlyphShadowColor,
            foregroundColor = RoiAccentColor.copy(alpha = 0.92f),
            strokeWidth = 2.1f,
        )
    } else if (minSide >= 28f) {
        val glyphR = (minSide * 0.28f).coerceIn(8f, 20f)
        drawCalibrationGlyph(
            icon = visualSpec.icon,
            center = Offset(cx, cy),
            radius = glyphR,
            shadowColor = GlyphShadowColor.copy(alpha = 0.45f),
            foregroundColor = RoiAccentColor.copy(alpha = 0.72f),
            strokeWidth = (glyphR * 0.12f).coerceIn(1.5f, 2.4f),
        )
    }

    // 四角高对比度拖拽手柄
    val corners = listOf(
        Offset(x1, y1),
        Offset(x2, y1),
        Offset(x1, y2),
        Offset(x2, y2),
    )
    corners.forEach { corner ->
        drawCircle(color = OverlayShadowColor, radius = 13f, center = corner)
        drawCircle(color = RoiAccentColor, radius = 10.5f, center = corner)
        drawCircle(color = Color.White, radius = 4.2f, center = corner)
    }
}

private fun DrawScope.drawPrecisionReticle(
    center: Offset,
    gap: Float,
    armEnd: Float,
    accentColor: Color,
) {
    val sx = center.x
    val sy = center.y
    drawDoubleLine(Offset(sx - armEnd, sy), Offset(sx - gap, sy), accentColor, 1.9f)
    drawDoubleLine(Offset(sx + gap, sy), Offset(sx + armEnd, sy), accentColor, 1.9f)
    drawDoubleLine(Offset(sx, sy - armEnd), Offset(sx, sy - gap), accentColor, 1.9f)
    drawDoubleLine(Offset(sx, sy + gap), Offset(sx, sy + armEnd), accentColor, 1.9f)
    drawCircle(color = OverlayShadowColor, radius = 3.4f, center = center)
    drawCircle(color = Color.White, radius = 1.7f, center = center)
}

private fun DrawScope.drawDoubleLine(
    start: Offset,
    end: Offset,
    accentColor: Color,
    strokeWidth: Float,
) {
    drawLine(
        color = OverlayShadowColor,
        start = start,
        end = end,
        strokeWidth = strokeWidth + 2.8f,
        cap = StrokeCap.Round,
    )
    drawLine(
        color = accentColor,
        start = start,
        end = end,
        strokeWidth = strokeWidth,
        cap = StrokeCap.Round,
    )
}
