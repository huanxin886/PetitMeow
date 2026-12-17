package com.aliothmoon.maafw.ui.customseq

import com.aliothmoon.maafw.customseq.ContentAreaCoordMapper
import android.graphics.Bitmap
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.Image
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.theme.MaaDesignTokens
import java.util.Locale
import kotlin.math.min

/**
 * 截图选点弹窗：仅用于编辑归一化坐标，绝不向游戏发送触控；
 * 严格剔除预览黑边（ContentScale.Fit 等比缩放）后通过 ContentAreaCoordMapper 反算 (u, v)。
 */
@Composable
fun ScreenshotPointPickerDialog(
    bitmap: Bitmap?,
    initialU: Double,
    initialV: Double,
    onRefresh: () -> Unit,
    onDismiss: () -> Unit,
    onConfirm: (Double, Double) -> Unit,
) {
    var pickedU by remember(initialU) { mutableStateOf(initialU.coerceIn(0.0, 1.0)) }
    var pickedV by remember(initialV) { mutableStateOf(initialV.coerceIn(0.0, 1.0)) }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(stringResource(R.string.custom_seq_picker_title)) },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
                Text(
                    text = stringResource(
                        R.string.custom_seq_picker_coords_fmt,
                        String.format(Locale.ROOT, "%.1f", pickedU * 100.0),
                        String.format(Locale.ROOT, "%.1f", pickedV * 100.0),
                    ),
                    style = MaterialTheme.typography.bodySmall,
                )
                BoxWithConstraints(
                    modifier = Modifier
                        .fillMaxWidth()
                        .aspectRatio(16f / 9f),
                ) {
                    val imgW = (bitmap?.width ?: 1280).toFloat()
                    val imgH = (bitmap?.height ?: 720).toFloat()
                    Box(
                        modifier = Modifier
                            .fillMaxSize()
                            .pointerInput(imgW, imgH) {
                                detectTapGestures { offset ->
                                    val boxW = size.width.toFloat()
                                    val boxH = size.height.toFloat()
                                    val scale = min(boxW / imgW, boxH / imgH)
                                    val drawW = imgW * scale
                                    val drawH = imgH * scale
                                    val left = (boxW - drawW) / 2f
                                    val top = (boxH - drawH) / 2f
                                    val norm = ContentAreaCoordMapper.pixelToNormalized(
                                        px = offset.x.toDouble(),
                                        py = offset.y.toDouble(),
                                        contentLeft = left.toDouble(),
                                        contentTop = top.toDouble(),
                                        contentWidth = drawW.toDouble(),
                                        contentHeight = drawH.toDouble(),
                                    )
                                    if (norm != null) {
                                        pickedU = norm.u
                                        pickedV = norm.v
                                    }
                                }
                            },
                    ) {
                        if (bitmap != null) {
                            Image(
                                bitmap = bitmap.asImageBitmap(),
                                contentDescription = stringResource(R.string.custom_seq_picker_title),
                                contentScale = ContentScale.Fit,
                                modifier = Modifier.fillMaxSize(),
                            )
                        } else {
                            Surface(
                                modifier = Modifier.fillMaxSize(),
                                color = MaterialTheme.colorScheme.surfaceVariant,
                                shape = RoundedCornerShape(8.dp),
                            ) {
                                Box(contentAlignment = Alignment.Center) {
                                    Text(
                                        text = stringResource(R.string.custom_seq_picker_no_frame),
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                                    )
                                }
                            }
                        }
                        Canvas(modifier = Modifier.fillMaxSize()) {
                            val scale = min(size.width / imgW, size.height / imgH)
                            val drawW = imgW * scale
                            val drawH = imgH * scale
                            val left = (size.width - drawW) / 2f
                            val top = (size.height - drawH) / 2f
                            val cx = left + (pickedU * drawW).toFloat()
                            val cy = top + (pickedV * drawH).toFloat()
                            val cross = 18f
                            drawLine(Color.Red, Offset(cx - cross, cy), Offset(cx + cross, cy), strokeWidth = 3f)
                            drawLine(Color.Red, Offset(cx, cy - cross), Offset(cx, cy + cross), strokeWidth = 3f)
                            drawCircle(Color.Red, radius = 10f, center = Offset(cx, cy), style = Stroke(width = 2.5f))
                        }
                    }
                }
            }
        },
        dismissButton = {
            Row(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                TextButton(onClick = onRefresh) {
                    Text(stringResource(R.string.custom_seq_picker_refresh))
                }
                TextButton(onClick = onDismiss) {
                    Text(stringResource(R.string.custom_seq_picker_cancel))
                }
            }
        },
        confirmButton = {
            FilledTonalButton(onClick = { onConfirm(pickedU, pickedV) }) {
                Text(stringResource(R.string.custom_seq_picker_confirm))
            }
        },
    )
}
