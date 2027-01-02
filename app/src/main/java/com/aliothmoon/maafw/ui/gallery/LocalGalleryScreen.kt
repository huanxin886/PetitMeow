package com.aliothmoon.maafw.ui.gallery

import com.aliothmoon.maafw.ui.components.PetitHelpButton
import android.content.Context
import android.content.Intent
import android.graphics.BitmapFactory
import android.util.LruCache
import android.widget.Toast
import androidx.annotation.StringRes
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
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
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material.icons.outlined.PhotoLibrary
import androidx.compose.material.icons.outlined.RestartAlt
import androidx.compose.material.icons.outlined.Share
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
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
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import androidx.core.content.FileProvider
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.gallery.GalleryCategory
import com.aliothmoon.maafw.gallery.GallerySortMode
import com.aliothmoon.maafw.gallery.GalleryTimeFilter
import com.aliothmoon.maafw.gallery.LocalScreenshotGalleryRepository
import com.aliothmoon.maafw.gallery.LocalScreenshotItem
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.components.maaClickable
import kotlinx.coroutines.withContext
import java.io.File
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.Locale
import kotlin.math.max
import kotlin.math.roundToInt

/** 本地焕彩 / 奇迹盛宴截图相册独立路由常量（零冲突设计，便于主壳挂接）。 */
object LocalGalleryRoutes {
    const val LOCAL_GALLERY = "local_gallery"
}

private val GALLERY_TIME_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("MM-dd HH:mm")
private const val THUMB_CACHE_MAX_ENTRIES = 64
private const val THUMB_MAX_DIM_PX = 480
private const val FULL_MAX_DIM_PX = 1920

/**
 * 本地焕彩鱼获与奇迹盛宴截图相册独立 Compose 页面（语义移植 #1597/#1588）：
 * - 只读扫描本仓 `radiant_screenshot.cpp` 输出目录及兼容新旧目录，严防 `../` 越界；
 * - 支持按分类/模式/时间/鱼种关键词筛选、双指缩放原图预览、安全删除二次确认与 FileProvider 系统分享。
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun LocalGalleryScreen(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
    piRootOverride: File? = null,
) {
    val context = LocalContext.current
    val repository = remember(piRootOverride, context) {
        val piRoot = piRootOverride
            ?: AppPaths.storageLayoutOrNull()?.piDir
            ?: File(context.getExternalFilesDir(null) ?: context.filesDir, "pi")
        LocalScreenshotGalleryRepository(piRoot = piRoot)
    }
    val vm: LocalGalleryViewModel = viewModel(
        factory = remember(repository) {
            object : ViewModelProvider.Factory {
                @Suppress("UNCHECKED_CAST")
                override fun <T : ViewModel> create(modelClass: Class<T>): T =
                    LocalGalleryViewModel(repository = repository) as T
            }
        },
    )
    val uiState by vm.uiState.collectAsStateWithLifecycle()
    val thumbCache = remember { LruCache<String, ImageBitmap>(THUMB_CACHE_MAX_ENTRIES) }
    var pendingDeleteItem by remember { mutableStateOf<LocalScreenshotItem?>(null) }

    Scaffold(
        modifier = modifier.fillMaxSize(),
        containerColor = MaterialTheme.colorScheme.background,
        topBar = {
            TopAppBar(
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.background,
                    titleContentColor = MaterialTheme.colorScheme.onBackground,
                ),
                title = {
                    Text(
                        text = stringResource(R.string.gallery_screen_title),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = MaaIcons.ArrowBack,
                            contentDescription = stringResource(R.string.common_back),
                        )
                    }
                },
                actions = {
                    IconButton(onClick = { vm.refresh() }) {
                        Icon(
                            imageVector = MaaIcons.Refresh,
                            contentDescription = stringResource(R.string.gallery_action_refresh),
                        )
                    }
                    PetitHelpButton(workbenchId = "gallery")
                },
            )
        },
    ) { padding ->
        val pagePad = MaaTheme.style.layout.pageHorizontalPadding
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(padding)
                .padding(horizontal = pagePad),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            // 概览统计 + 搜索框
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                MaaToneBadge(
                    text = stringResource(R.string.gallery_count_total_fmt, uiState.summary.totalCount),
                    tone = MaaTheme.palette.info,
                )
                MaaToneBadge(
                    text = stringResource(R.string.gallery_count_radiant_fmt, uiState.summary.radiantCount),
                    tone = MaaTheme.palette.warning,
                )
                MaaToneBadge(
                    text = stringResource(R.string.gallery_count_feast_fmt, uiState.summary.feastCount),
                    tone = MaaTheme.palette.violet,
                )
            }

            OutlinedTextField(
                value = uiState.filter.query,
                onValueChange = vm::updateQuery,
                label = { Text(text = stringResource(R.string.gallery_search_hint)) },
                singleLine = true,
                modifier = Modifier.fillMaxWidth(),
            )

            // 分类 + 时间范围筛选
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                MaaChoiceChip(
                    label = stringResource(R.string.gallery_filter_all),
                    selected = uiState.filter.category == null,
                    onClick = { vm.selectCategory(null) },
                )
                MaaChoiceChip(
                    label = stringResource(R.string.gallery_category_radiant),
                    selected = uiState.filter.category == GalleryCategory.RADIANT_FISH,
                    onClick = { vm.selectCategory(GalleryCategory.RADIANT_FISH) },
                )
                MaaChoiceChip(
                    label = stringResource(R.string.gallery_category_feast),
                    selected = uiState.filter.category == GalleryCategory.MIRACLE_FEAST,
                    onClick = { vm.selectCategory(GalleryCategory.MIRACLE_FEAST) },
                )
                GalleryTimeFilter.entries.forEach { tf ->
                    MaaChoiceChip(
                        label = stringResource(timeFilterRes(tf)),
                        selected = uiState.filter.timeFilter == tf && uiState.filter.dayKeyFilter == null,
                        onClick = { vm.selectTimeFilter(tf) },
                    )
                }
            }

            // 模式来源 + 排序筛选
            if (uiState.summary.availableModes.isNotEmpty()) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    uiState.summary.availableModes.forEach { mode ->
                        MaaChoiceChip(
                            label = stringResource(modeTagLabelRes(mode)),
                            selected = uiState.filter.modeTag == mode,
                            onClick = { vm.selectModeTag(mode) },
                        )
                    }
                    GallerySortMode.entries.forEach { sort ->
                        MaaChoiceChip(
                            label = stringResource(sortModeLabelRes(sort)),
                            selected = uiState.filter.sortMode == sort,
                            onClick = { vm.selectSortMode(sort) },
                        )
                    }
                }
            }

            if (uiState.isLoading && uiState.allItems.isEmpty()) {
                Box(
                    modifier = Modifier
                        .weight(1f)
                        .fillMaxWidth(),
                    contentAlignment = Alignment.Center,
                ) {
                    CircularProgressIndicator()
                }
            } else if (uiState.filteredItems.isEmpty()) {
                Box(
                    modifier = Modifier
                        .weight(1f)
                        .fillMaxWidth(),
                    contentAlignment = Alignment.Center,
                ) {
                    MaaEmptyState(
                        icon = Icons.Outlined.PhotoLibrary,
                        title = stringResource(R.string.gallery_empty_title),
                        hint = stringResource(R.string.gallery_empty_hint),
                    )
                }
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
                        contentPadding = PaddingValues(bottom = MaaDesignTokens.Spacing.lg),
                    ) {
                        items(uiState.filteredItems, key = { it.canonicalPath }) { item ->
                            GalleryThumbTile(
                                item = item,
                                thumbCache = thumbCache,
                                onClick = { vm.openPreview(item) },
                            )
                        }
                    }
                }
            }
        }
    }

    uiState.previewItem?.let { item ->
        GalleryLightboxDialog(
            item = item,
            onDismiss = vm::closePreview,
            onShare = {
                val safeFile = vm.validateShareableFile(item).getOrNull()
                if (safeFile == null || !shareScreenshotViaFileProvider(context, safeFile)) {
                    Toast.makeText(context, R.string.gallery_toast_share_failed, Toast.LENGTH_SHORT).show()
                }
            },
            onRequestDelete = { pendingDeleteItem = item },
        )
    }

    pendingDeleteItem?.let { target ->
        OpaqueTheme {
            AlertDialog(
                onDismissRequest = { pendingDeleteItem = null },
                title = { Text(text = stringResource(R.string.gallery_delete_confirm_title)) },
                text = { Text(text = stringResource(R.string.gallery_delete_confirm_body_fmt, target.fileName)) },
                confirmButton = {
                    TextButton(
                        onClick = {
                            pendingDeleteItem = null
                            vm.deleteItem(target) { ok ->
                                if (ok) {
                                    thumbCache.remove(target.canonicalPath)
                                    Toast.makeText(context, R.string.gallery_toast_deleted, Toast.LENGTH_SHORT).show()
                                } else {
                                    Toast.makeText(
                                        context,
                                        R.string.gallery_toast_delete_failed,
                                        Toast.LENGTH_SHORT,
                                    ).show()
                                }
                            }
                        },
                    ) {
                        Text(
                            text = stringResource(R.string.common_delete),
                            color = MaterialTheme.colorScheme.error,
                        )
                    }
                },
                dismissButton = {
                    TextButton(onClick = { pendingDeleteItem = null }) {
                        Text(text = stringResource(R.string.dialog_cancel))
                    }
                },
            )
        }
    }
}

@Composable
private fun GalleryThumbTile(
    item: LocalScreenshotItem,
    thumbCache: LruCache<String, ImageBitmap>,
    onClick: () -> Unit,
) {
    val shape = RoundedCornerShape(MaaTheme.style.radii.card)
    var bitmap by remember(item.canonicalPath) { mutableStateOf(thumbCache.get(item.canonicalPath)) }
    var failed by remember(item.canonicalPath) { mutableStateOf(false) }

    LaunchedEffect(item.canonicalPath) {
        if (bitmap != null) return@LaunchedEffect
        val decoded = withContext(MaaDispatchers.IO) {
            decodeSampledBitmap(item.file, THUMB_MAX_DIM_PX)
        }
        if (decoded != null) {
            thumbCache.put(item.canonicalPath, decoded)
            bitmap = decoded
        } else {
            failed = true
        }
    }

    val timeLabel = remember(item.capturedAtMs) {
        runCatching {
            Instant.ofEpochMilli(item.capturedAtMs)
                .atZone(ZoneId.systemDefault())
                .format(GALLERY_TIME_FMT)
        }.getOrDefault(item.dayKey)
    }

    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .maaClickable(shape = shape, onClick = onClick),
        shape = shape,
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outline.copy(alpha = 0.35f)),
    ) {
        Column {
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .aspectRatio(16f / 9f)
                    .background(MaterialTheme.colorScheme.surfaceVariant),
                contentAlignment = Alignment.Center,
            ) {
                when {
                    bitmap != null -> Image(
                        bitmap = bitmap!!,
                        contentDescription = item.fileName,
                        contentScale = ContentScale.Crop,
                        modifier = Modifier.fillMaxSize(),
                    )
                    failed -> Icon(
                        imageVector = Icons.Outlined.BrokenImage,
                        contentDescription = null,
                        tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    else -> CircularProgressIndicator(modifier = Modifier.size(20.dp), strokeWidth = 2.dp)
                }
            }
            Column(
                modifier = Modifier.padding(horizontal = 8.dp, vertical = 6.dp),
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Text(
                    text = item.speciesHint.ifBlank { stringResource(modeTagLabelRes(item.modeTag)) },
                    style = MaterialTheme.typography.labelMedium,
                    fontWeight = FontWeight.SemiBold,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        text = timeLabel,
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        maxLines = 1,
                    )
                    Text(
                        text = formatFileSize(item.fileSizeBytes),
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        maxLines = 1,
                    )
                }
            }
        }
    }
}

@Composable
private fun GalleryLightboxDialog(
    item: LocalScreenshotItem,
    onDismiss: () -> Unit,
    onShare: () -> Unit,
    onRequestDelete: () -> Unit,
) {
    var fullBitmap by remember(item.canonicalPath) { mutableStateOf<ImageBitmap?>(null) }
    var failed by remember(item.canonicalPath) { mutableStateOf(false) }
    var scale by remember(item.canonicalPath) { mutableFloatStateOf(1f) }
    var offset by remember(item.canonicalPath) { mutableStateOf(Offset.Zero) }
    var boxSize by remember { mutableStateOf(IntSize.Zero) }

    LaunchedEffect(item.canonicalPath) {
        val decoded = withContext(MaaDispatchers.IO) {
            decodeSampledBitmap(item.file, FULL_MAX_DIM_PX)
        }
        if (decoded != null) {
            fullBitmap = decoded
        } else {
            failed = true
        }
    }

    val timeLabel = remember(item.capturedAtMs) {
        runCatching {
            Instant.ofEpochMilli(item.capturedAtMs)
                .atZone(ZoneId.systemDefault())
                .format(GALLERY_TIME_FMT)
        }.getOrDefault(item.dayKey)
    }

    Dialog(
        onDismissRequest = onDismiss,
        properties = DialogProperties(usePlatformDefaultWidth = false),
    ) {
        Box(
            modifier = Modifier
                .fillMaxSize()
                .background(Color.Black.copy(alpha = 0.94f)),
        ) {
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .onSizeChanged { boxSize = it }
                    .pointerInput(item.canonicalPath) {
                        detectTransformGestures { _, pan, zoom, _ ->
                            val nextScale = (scale * zoom).coerceIn(1f, 4f)
                            scale = nextScale
                            if (nextScale <= 1.01f) {
                                offset = Offset.Zero
                            } else {
                                val maxX = (boxSize.width * (nextScale - 1f)) * 0.5f
                                val maxY = (boxSize.height * (nextScale - 1f)) * 0.5f
                                offset = Offset(
                                    x = (offset.x + pan.x).coerceIn(-maxX, maxX),
                                    y = (offset.y + pan.y).coerceIn(-maxY, maxY),
                                )
                            }
                        }
                    }
                    .pointerInput(item.canonicalPath) {
                        detectTapGestures(
                            onDoubleTap = {
                                scale = 1f
                                offset = Offset.Zero
                            },
                        )
                    },
                contentAlignment = Alignment.Center,
            ) {
                when {
                    fullBitmap != null -> Image(
                        bitmap = fullBitmap!!,
                        contentDescription = item.fileName,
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
                    failed -> Icon(
                        imageVector = Icons.Outlined.BrokenImage,
                        contentDescription = null,
                        tint = Color.White.copy(alpha = 0.7f),
                        modifier = Modifier.size(48.dp),
                    )
                    else -> CircularProgressIndicator(color = Color.White)
                }
            }

            // 顶部信息与操作栏
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .align(Alignment.TopCenter)
                    .background(Color.Black.copy(alpha = 0.55f))
                    .padding(horizontal = 8.dp, vertical = 10.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                IconButton(onClick = onDismiss) {
                    Icon(
                        imageVector = Icons.Outlined.Close,
                        contentDescription = stringResource(R.string.common_close),
                        tint = Color.White,
                    )
                }
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = item.speciesHint.ifBlank { stringResource(modeTagLabelRes(item.modeTag)) },
                        style = MaterialTheme.typography.titleSmall,
                        color = Color.White,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = "$timeLabel · ${formatFileSize(item.fileSizeBytes)}",
                        style = MaterialTheme.typography.labelSmall,
                        color = Color.White.copy(alpha = 0.78f),
                        maxLines = 1,
                    )
                }
                IconButton(
                    onClick = {
                        scale = 1f
                        offset = Offset.Zero
                    },
                ) {
                    Icon(
                        imageVector = Icons.Outlined.RestartAlt,
                        contentDescription = stringResource(R.string.gallery_action_reset_zoom),
                        tint = Color.White,
                    )
                }
                IconButton(onClick = onShare) {
                    Icon(
                        imageVector = Icons.Outlined.Share,
                        contentDescription = stringResource(R.string.gallery_action_share),
                        tint = Color.White,
                    )
                }
                IconButton(onClick = onRequestDelete) {
                    Icon(
                        imageVector = Icons.Outlined.DeleteOutline,
                        contentDescription = stringResource(R.string.common_delete),
                        tint = Color(0xFFFF8A80),
                    )
                }
            }
        }
    }
}

private fun decodeSampledBitmap(file: File, maxDimPx: Int): ImageBitmap? = runCatching {
    val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
    BitmapFactory.decodeFile(file.path, bounds)
    if (bounds.outWidth <= 0 || bounds.outHeight <= 0) return null
    val longest = max(bounds.outWidth, bounds.outHeight)
    var sample = 1
    while (longest / (sample * 2) >= maxDimPx) {
        sample *= 2
    }
    val opts = BitmapFactory.Options().apply { inSampleSize = sample }
    BitmapFactory.decodeFile(file.path, opts)?.asImageBitmap()
}.getOrNull()

private fun shareScreenshotViaFileProvider(context: Context, safeFile: File): Boolean = runCatching {
    val authority = "${context.packageName}.fileprovider"
    val uri = FileProvider.getUriForFile(context, authority, safeFile)
    val mimeType = when (safeFile.extension.lowercase()) {
        "jpg", "jpeg" -> "image/jpeg"
        "webp" -> "image/webp"
        else -> "image/png"
    }
    val sendIntent = Intent(Intent.ACTION_SEND).apply {
        type = mimeType
        putExtra(Intent.EXTRA_STREAM, uri)
        addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
    }
    val chooser = Intent.createChooser(sendIntent, context.getString(R.string.gallery_share_chooser_title)).apply {
        addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
    }
    context.startActivity(chooser)
    true
}.getOrDefault(false)

private fun formatFileSize(bytes: Long): String = when {
    bytes >= 1024L * 1024L -> String.format(Locale.US, "%.1f MB", bytes.toDouble() / (1024.0 * 1024.0))
    bytes >= 1024L -> "${(bytes.toDouble() / 1024.0).roundToInt()} KB"
    else -> "$bytes B"
}

@StringRes
private fun timeFilterRes(filter: GalleryTimeFilter): Int = when (filter) {
    GalleryTimeFilter.ALL -> R.string.gallery_time_all
    GalleryTimeFilter.TODAY -> R.string.gallery_time_today
    GalleryTimeFilter.LAST_7_DAYS -> R.string.gallery_time_7d
    GalleryTimeFilter.LAST_30_DAYS -> R.string.gallery_time_30d
}

@StringRes
private fun sortModeLabelRes(mode: GallerySortMode): Int = when (mode) {
    GallerySortMode.NEWEST_FIRST -> R.string.gallery_sort_newest
    GallerySortMode.OLDEST_FIRST -> R.string.gallery_sort_oldest
    GallerySortMode.SIZE_DESC -> R.string.gallery_sort_size
}

@StringRes
private fun modeTagLabelRes(modeTag: String): Int = when (modeTag.lowercase()) {
    "miracle_feast" -> R.string.gallery_category_feast
    "pond", "inland_lake" -> R.string.gallery_mode_pond
    "coastal", "coast" -> R.string.gallery_mode_coastal
    "river" -> R.string.gallery_mode_river
    "bazaar_bridge" -> R.string.gallery_mode_bazaar_bridge
    "spot", "fixed" -> R.string.gallery_mode_spot
    else -> R.string.gallery_mode_catch
}
