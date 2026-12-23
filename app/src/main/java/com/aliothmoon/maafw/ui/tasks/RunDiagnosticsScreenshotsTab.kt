package com.aliothmoon.maafw.ui.tasks

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.gestures.detectTransformGestures
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.BrokenImage
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.PhotoLibrary
import androidx.compose.material.icons.outlined.RestartAlt
import androidx.compose.material.icons.outlined.Shield
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.telemetry.RunDiagnosticsStore
import com.aliothmoon.maafw.telemetry.SnapshotItem
import com.aliothmoon.maafw.telemetry.SnapshotSource
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import java.text.SimpleDateFormat
import java.util.Date
import kotlin.math.roundToInt
import kotlinx.coroutines.withContext

/** 诊断弹窗「脱敏截图」页：按来源筛选并网格展示 UID 遮罩缩略图 */
@Composable
internal fun MaskedScreenshotsTab(
    snapshots: List<SnapshotItem>,
    timeFormatter: SimpleDateFormat,
    onOpenPreview: (SnapshotItem) -> Unit,
) {
    var filterSource by rememberSaveable { mutableStateOf<String?>(null) }
    val filtered = remember(snapshots, filterSource) {
        when (filterSource) {
            SnapshotSource.RUN_DIAGNOSTICS.name -> snapshots.filter { it.source == SnapshotSource.RUN_DIAGNOSTICS }
            SnapshotSource.ON_ERROR.name -> snapshots.filter { it.source == SnapshotSource.ON_ERROR }
            SnapshotSource.INSPECT.name -> snapshots.filter { it.source == SnapshotSource.INSPECT }
            else -> snapshots
        }
    }

    Column(
        modifier = Modifier.fillMaxSize(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        Surface(
            shape = RoundedCornerShape(MaaTheme.style.radii.button),
            color = MaaTheme.palette.info.container.copy(alpha = 0.65f),
            modifier = Modifier.fillMaxWidth(),
        ) {
            Row(
                modifier = Modifier.padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = 6.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                Icon(
                    imageVector = Icons.Outlined.Shield,
                    contentDescription = null,
                    tint = MaaTheme.palette.info.content,
                    modifier = Modifier.size(16.dp),
                )
                Text(
                    text = stringResource(R.string.diag_shots_privacy_banner),
                    style = MaterialTheme.typography.labelSmall,
                    color = MaaTheme.palette.info.content,
                )
            }
        }

        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            MaaChoiceChip(
                label = stringResource(R.string.diag_shots_filter_all),
                selected = filterSource == null,
                onClick = { filterSource = null },
            )
            MaaChoiceChip(
                label = stringResource(R.string.diag_shots_filter_runs),
                selected = filterSource == SnapshotSource.RUN_DIAGNOSTICS.name,
                onClick = { filterSource = SnapshotSource.RUN_DIAGNOSTICS.name },
            )
            MaaChoiceChip(
                label = stringResource(R.string.diag_shots_filter_on_error),
                selected = filterSource == SnapshotSource.ON_ERROR.name,
                onClick = { filterSource = SnapshotSource.ON_ERROR.name },
            )
            MaaChoiceChip(
                label = stringResource(R.string.diag_shots_filter_inspect),
                selected = filterSource == SnapshotSource.INSPECT.name,
                onClick = { filterSource = SnapshotSource.INSPECT.name },
            )
        }

        if (filtered.isEmpty()) {
            MaaEmptyState(
                icon = Icons.Outlined.PhotoLibrary,
                title = stringResource(R.string.diag_shots_empty_title),
                hint = stringResource(R.string.diag_shots_empty_hint),
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth(),
            )
        } else {
            BoxWithConstraints(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth(),
            ) {
                val columns = if (maxWidth >= 560.dp) 3 else 2
                LazyVerticalGrid(
                    columns = GridCells.Fixed(columns),
                    modifier = Modifier.fillMaxSize(),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                    contentPadding = PaddingValues(bottom = MaaDesignTokens.Spacing.sm),
                ) {
                    items(filtered, key = { it.file.absolutePath }) { item ->
                        MaskedSnapshotTile(
                            item = item,
                            timeLabel = timeFormatter.format(Date(item.modifiedAtMs)),
                            onClick = { onOpenPreview(item) },
                        )
                    }
                }
            }
        }
    }
}

/** 网格中的单张脱敏缩略图卡片，异步解码并强制应用 UID 遮罩 */
@Composable
private fun MaskedSnapshotTile(
    item: SnapshotItem,
    timeLabel: String,
    onClick: () -> Unit,
) {
    var thumb by remember(item.file.absolutePath, item.modifiedAtMs) { mutableStateOf<ImageBitmap?>(null) }
    var failed by remember(item.file.absolutePath, item.modifiedAtMs) { mutableStateOf(false) }

    LaunchedEffect(item.file.absolutePath, item.modifiedAtMs) {
        val decoded = withContext(MaaDispatchers.IO) {
            // 无论来源是否已落盘脱敏，展示前一律经 UidMasker 涂黑右下角 UID
            RunDiagnosticsStore.decodeMaskedBitmap(item.file, maxSidePx = 480)?.asImageBitmap()
        }
        thumb = decoded
        failed = decoded == null
    }

    val sourceLabel = when (item.source) {
        SnapshotSource.RUN_DIAGNOSTICS -> stringResource(R.string.diag_shots_filter_runs)
        SnapshotSource.ON_ERROR -> stringResource(R.string.diag_shots_filter_on_error)
        SnapshotSource.INSPECT -> stringResource(R.string.diag_shots_filter_inspect)
    }
    val sizeKb = ((item.sizeBytes + 1023L) / 1024L).coerceAtLeast(1L)

    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(MaaTheme.style.radii.card))
            .clickable(onClick = onClick),
        shape = RoundedCornerShape(MaaTheme.style.radii.card),
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        border = BorderStroke(MaaDesignTokens.Separator.thickness, MaterialTheme.colorScheme.outlineVariant),
    ) {
        Column {
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .aspectRatio(16f / 9f)
                    .background(MaterialTheme.colorScheme.surfaceContainerHighest),
                contentAlignment = Alignment.Center,
            ) {
                val bmp = thumb
                when {
                    bmp != null -> Image(
                        bitmap = bmp,
                        contentDescription = item.name,
                        contentScale = ContentScale.Crop,
                        modifier = Modifier.fillMaxSize(),
                    )
                    failed -> Icon(
                        imageVector = Icons.Outlined.BrokenImage,
                        contentDescription = null,
                        tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    else -> CircularProgressIndicator(
                        strokeWidth = 2.dp,
                        modifier = Modifier.size(20.dp),
                    )
                }
                TaskInlineBadge(
                    label = stringResource(R.string.diag_shots_badge_masked),
                    contentColor = Color.White,
                    containerColor = Color.Black.copy(alpha = 0.68f),
                    modifier = Modifier
                        .align(Alignment.BottomEnd)
                        .padding(4.dp),
                )
            }
            Column(
                modifier = Modifier.padding(horizontal = 8.dp, vertical = 6.dp),
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Text(
                    text = item.name,
                    style = MaterialTheme.typography.labelSmall.copy(fontFamily = FontFamily.Monospace),
                    color = MaterialTheme.colorScheme.onSurface,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Text(
                    text = "$sourceLabel · $timeLabel · ${sizeKb}KB",
                    style = MaterialTheme.typography.labelSmall.copy(fontSize = 10.sp),
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
    }
}

/** 全屏双指缩放、平移与双击放大预览弹窗，展示经 UID 脱敏遮罩处理后的大图 */
@Composable
internal fun PinchZoomSnapshotDialog(
    item: SnapshotItem,
    timeFormatter: SimpleDateFormat,
    onDismiss: () -> Unit,
) {
    var fullImage by remember(item.file.absolutePath, item.modifiedAtMs) { mutableStateOf<ImageBitmap?>(null) }
    var decodeFailed by remember(item.file.absolutePath, item.modifiedAtMs) { mutableStateOf(false) }
    var scale by remember(item.file.absolutePath) { mutableFloatStateOf(1f) }
    var offset by remember(item.file.absolutePath) { mutableStateOf(Offset.Zero) }
    var viewport by remember { mutableStateOf(IntSize.Zero) }

    LaunchedEffect(item.file.absolutePath, item.modifiedAtMs) {
        val bmp = withContext(MaaDispatchers.IO) {
            RunDiagnosticsStore.decodeMaskedBitmap(item.file, maxSidePx = 1920)?.asImageBitmap()
        }
        fullImage = bmp
        decodeFailed = bmp == null
    }

    fun clampOffset(raw: Offset, targetScale: Float): Offset {
        if (targetScale <= 1f || viewport.width == 0 || viewport.height == 0) return Offset.Zero
        val maxX = (viewport.width * (targetScale - 1f)) * 0.5f
        val maxY = (viewport.height * (targetScale - 1f)) * 0.5f
        return Offset(
            x = raw.x.coerceIn(-maxX, maxX),
            y = raw.y.coerceIn(-maxY, maxY),
        )
    }

    Dialog(
        onDismissRequest = onDismiss,
        properties = DialogProperties(usePlatformDefaultWidth = false),
    ) {
        Box(
            modifier = Modifier
                .fillMaxSize()
                .background(Color.Black.copy(alpha = 0.95f)),
        ) {
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .onSizeChanged { viewport = it }
                    .pointerInput(item.file.absolutePath) {
                        detectTransformGestures { _, pan, zoom, _ ->
                            val nextScale = (scale * zoom).coerceIn(1f, MAX_PREVIEW_ZOOM)
                            scale = nextScale
                            offset = if (nextScale <= 1.01f) {
                                Offset.Zero
                            } else {
                                clampOffset(offset + pan, nextScale)
                            }
                        }
                    }
                    .pointerInput(item.file.absolutePath) {
                        detectTapGestures(
                            onDoubleTap = {
                                if (scale > 1.2f) {
                                    scale = 1f
                                    offset = Offset.Zero
                                } else {
                                    scale = 2.5f
                                }
                            },
                        )
                    },
                contentAlignment = Alignment.Center,
            ) {
                val bmp = fullImage
                when {
                    bmp != null -> Image(
                        bitmap = bmp,
                        contentDescription = item.name,
                        contentScale = ContentScale.Fit,
                        modifier = Modifier
                            .fillMaxSize()
                            .graphicsLayer {
                                scaleX = scale
                                scaleY = scale
                                translationX = offset.x
                                translationY = offset.y
                            },
                    )
                    decodeFailed -> Column(
                        horizontalAlignment = Alignment.CenterHorizontally,
                        verticalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.BrokenImage,
                            contentDescription = null,
                            tint = Color.White.copy(alpha = 0.7f),
                            modifier = Modifier.size(36.dp),
                        )
                        Text(
                            text = stringResource(R.string.diag_shots_decode_failed),
                            color = Color.White.copy(alpha = 0.8f),
                            style = MaterialTheme.typography.bodySmall,
                        )
                    }
                    else -> CircularProgressIndicator(color = Color.White)
                }
            }

            // 顶部浮层信息与重置/关闭控制栏
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .align(Alignment.TopCenter)
                    .background(Color.Black.copy(alpha = 0.6f))
                    .padding(horizontal = 12.dp, vertical = 10.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = item.name,
                        style = MaterialTheme.typography.labelLarge.copy(fontFamily = FontFamily.Monospace),
                        color = Color.White,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = "${timeFormatter.format(Date(item.modifiedAtMs))} · ${stringResource(R.string.diag_shots_badge_masked)}",
                        style = MaterialTheme.typography.labelSmall,
                        color = Color.White.copy(alpha = 0.75f),
                        maxLines = 1,
                    )
                }
                TaskInlineBadge(
                    label = stringResource(R.string.diag_shots_preview_zoom_fmt, (scale * 100f).roundToInt()),
                    contentColor = Color.White,
                    containerColor = Color.White.copy(alpha = 0.16f),
                    monospace = true,
                )
                IconButton(
                    onClick = {
                        scale = 1f
                        offset = Offset.Zero
                    },
                ) {
                    Icon(
                        imageVector = Icons.Outlined.RestartAlt,
                        contentDescription = stringResource(R.string.diag_shots_preview_reset),
                        tint = Color.White,
                    )
                }
                IconButton(onClick = onDismiss) {
                    Icon(
                        imageVector = Icons.Outlined.Close,
                        contentDescription = stringResource(R.string.common_close),
                        tint = Color.White,
                    )
                }
            }
        }
    }
}

private const val MAX_PREVIEW_ZOOM = 5f
