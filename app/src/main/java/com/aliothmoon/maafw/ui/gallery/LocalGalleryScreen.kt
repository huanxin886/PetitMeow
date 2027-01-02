package com.aliothmoon.maafw.ui.gallery

import com.aliothmoon.maafw.ui.components.PetitHelpButton
import android.content.Context
import android.content.Intent
import android.graphics.BitmapFactory
import android.util.LruCache
import android.widget.Toast
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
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
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.BrokenImage
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.Checklist
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material.icons.outlined.Map
import androidx.compose.material.icons.outlined.PhotoLibrary
import androidx.compose.material.icons.outlined.RestartAlt
import androidx.compose.material.icons.outlined.Share
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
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
import androidx.compose.runtime.rememberCoroutineScope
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
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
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
import com.aliothmoon.maafw.gallery.GalleryBatchExportOptions
import com.aliothmoon.maafw.gallery.GalleryBatchExportResult
import com.aliothmoon.maafw.gallery.GalleryBatchExporter
import com.aliothmoon.maafw.gallery.GalleryCategory
import com.aliothmoon.maafw.gallery.GalleryExportEntry
import com.aliothmoon.maafw.gallery.GalleryExportProgress
import com.aliothmoon.maafw.gallery.GallerySelectionHelper
import com.aliothmoon.maafw.gallery.GallerySortMode
import com.aliothmoon.maafw.gallery.GalleryTimeFilter
import com.aliothmoon.maafw.gallery.HdStitchGalleryRepository
import com.aliothmoon.maafw.gallery.HdStitchItem
import com.aliothmoon.maafw.gallery.HdStitchManifest
import com.aliothmoon.maafw.gallery.LocalScreenshotGalleryRepository
import com.aliothmoon.maafw.gallery.LocalScreenshotItem
import com.aliothmoon.maafw.gallery.SafTreeExportDestination
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.components.maaClickable
import java.io.File
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.Locale
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Job
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/** 本地焕彩 / 奇迹盛宴截图与全岛高清拼图相册独立路由常量（零冲突设计，便于主壳挂接）。 */
object LocalGalleryRoutes {
    const val LOCAL_GALLERY = "local_gallery"
}

private enum class GallerySectionTab {
    SCREENSHOTS,
    HD_STITCHES,
}

private val GALLERY_TIME_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("MM-dd HH:mm")
private const val THUMB_CACHE_MAX_ENTRIES = 64
private const val THUMB_MAX_DIM_PX = 480
private const val FULL_MAX_DIM_PX = 1920
private const val HD_STITCH_ONE_TO_ONE_MAX_DIM_PX = 4096

/**
 * 本地焕彩鱼获、奇迹盛宴截图与全岛高清拼图相册独立 Compose 页面（语义移植 #1597/#1588/#1896）：
 * - 只读扫描本仓 `radiant_screenshot.cpp` 输出目录与 `cache/islands/_stitches/`，严防 `../` 越界；
 * - 新增「全岛拼图」Tab 与 `1:1` 原始像素拖动缩放预览；
 * - 支持多选 / 反选、SAF 目标目录树批量增量导出（跳过同名已存在文件）与可选按脱敏账号目录分组。
 */
@OptIn(ExperimentalMaterial3Api::class, ExperimentalLayoutApi::class)
@Composable
fun LocalGalleryScreen(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
    piRootOverride: File? = null,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val resolvedPiRoot = remember(piRootOverride, context) {
        piRootOverride
            ?: AppPaths.storageLayoutOrNull()?.piDir
            ?: File(context.getExternalFilesDir(null) ?: context.filesDir, "pi")
    }
    val repository = remember(resolvedPiRoot) {
        LocalScreenshotGalleryRepository(piRoot = resolvedPiRoot)
    }
    val hdStitchRepo = remember(resolvedPiRoot) {
        HdStitchGalleryRepository(piRoot = resolvedPiRoot)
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
    val accountRegistry by AccountScopedStatsBus.registryState.collectAsStateWithLifecycle()
    val thumbCache = remember { LruCache<String, ImageBitmap>(THUMB_CACHE_MAX_ENTRIES) }

    var activeTabName by rememberSaveable { mutableStateOf(GallerySectionTab.SCREENSHOTS.name) }
    val activeTab = remember(activeTabName) {
        runCatching { GallerySectionTab.valueOf(activeTabName) }.getOrDefault(GallerySectionTab.SCREENSHOTS)
    }

    var hdStitches by remember { mutableStateOf<List<HdStitchItem>>(emptyList()) }
    var hdStitchLoading by remember { mutableStateOf(false) }
    var previewStitch by remember { mutableStateOf<HdStitchItem?>(null) }
    var pendingDeleteItem by remember { mutableStateOf<LocalScreenshotItem?>(null) }
    var pendingDeleteStitch by remember { mutableStateOf<HdStitchItem?>(null) }

    // 批量多选与 SAF 增量导出状态
    var selectionMode by rememberSaveable { mutableStateOf(false) }
    var selectedIds by remember { mutableStateOf<Set<String>>(emptySet()) }
    var incrementalExport by rememberSaveable { mutableStateOf(true) }
    var groupByAccountSubfolder by rememberSaveable { mutableStateOf(false) }
    var exportJob by remember { mutableStateOf<Job?>(null) }
    var exportProgress by remember { mutableStateOf<GalleryExportProgress?>(null) }
    var lastExportResult by remember { mutableStateOf<GalleryBatchExportResult?>(null) }
    var pendingExportEntries by remember { mutableStateOf<List<GalleryExportEntry>>(emptyList()) }
    var pendingExportIsStitch by remember { mutableStateOf(false) }

    fun refreshHdStitches() {
        scope.launch {
            hdStitchLoading = true
            val scanned = withContext(MaaDispatchers.IO) { hdStitchRepo.scanAll() }
            hdStitches = scanned
            hdStitchLoading = false
            previewStitch = previewStitch?.let { cur ->
                scanned.firstOrNull { it.canonicalPath == cur.canonicalPath }
            }
        }
    }

    LaunchedEffect(hdStitchRepo) {
        refreshHdStitches()
    }

    // 切换页签时清空旧选区，避免跨页签误导出
    LaunchedEffect(activeTab) {
        selectedIds = GallerySelectionHelper.clearSelection()
    }

    // 当前页签的脱敏账号分组目录名（零明文 UID）
    val currentAccountSubfolder = remember(accountRegistry) {
        val activeEntry = accountRegistry.accounts.firstOrNull {
            it.accountKey == accountRegistry.activeAccountKey
        }
        GalleryBatchExporter.sanitizeAccountSubfolderName(
            accountKey = accountRegistry.activeAccountKey,
            accountAlias = activeEntry?.alias,
            slotNumber = activeEntry?.slotNumber,
        )
    }

    val visibleIds = remember(activeTab, uiState.filteredItems, hdStitches) {
        if (activeTab == GallerySectionTab.HD_STITCHES) {
            hdStitches.map { it.canonicalPath }
        } else {
            uiState.filteredItems.map { it.canonicalPath }
        }
    }

    val safTreeLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocumentTree(),
    ) { treeUri ->
        val entries = pendingExportEntries
        val isStitch = pendingExportIsStitch
        pendingExportEntries = emptyList()
        if (treeUri == null || entries.isEmpty()) return@rememberLauncherForActivityResult

        exportJob?.cancel()
        lastExportResult = null
        exportProgress = GalleryExportProgress(
            processed = 0,
            total = entries.size,
            exported = 0,
            skipped = 0,
            failed = 0,
        )
        exportJob = scope.launch {
            try {
                val destination = SafTreeExportDestination(context = context, treeUri = treeUri)
                val validator: (File) -> Result<File> = if (isStitch) {
                    hdStitchRepo::validateContainedImageFile
                } else {
                    repository::validateShareableFile
                }
                val result = withContext(MaaDispatchers.IO) {
                    GalleryBatchExporter.exportBatch(
                        entries = entries,
                        destination = destination,
                        validator = validator,
                        options = GalleryBatchExportOptions(
                            incrementalSkipExisting = incrementalExport,
                            groupByAccountSubfolder = groupByAccountSubfolder,
                        ),
                        onProgress = { progress -> exportProgress = progress },
                    )
                }
                lastExportResult = result
                exportProgress = null
                exportJob = null
            } catch (cancelled: CancellationException) {
                exportProgress = null
                exportJob = null
                lastExportResult = GalleryBatchExportResult(
                    total = entries.size,
                    cancelled = true,
                )
                throw cancelled
            }
        }
    }

    fun launchBatchExport(entries: List<GalleryExportEntry>, isStitch: Boolean) {
        if (entries.isEmpty() || exportJob?.isActive == true) return
        pendingExportEntries = entries
        pendingExportIsStitch = isStitch
        safTreeLauncher.launch(null)
    }

    val isExporting = exportJob?.isActive == true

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
                    IconButton(
                        enabled = !isExporting,
                        onClick = {
                            selectionMode = !selectionMode
                            if (!selectionMode) {
                                selectedIds = GallerySelectionHelper.clearSelection()
                            }
                        },
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Checklist,
                            contentDescription = stringResource(R.string.hd_stitch_batch_select_toggle),
                            tint = if (selectionMode) {
                                MaterialTheme.colorScheme.primary
                            } else {
                                MaterialTheme.colorScheme.onBackground
                            },
                        )
                    }
                    IconButton(
                        enabled = !isExporting,
                        onClick = {
                            vm.refresh()
                            refreshHdStitches()
                        },
                    ) {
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
            // 顶层相册来源页签：焕彩/盛宴截图 | 全岛拼图
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                MaaChoiceChip(
                    label = stringResource(
                        R.string.hd_stitch_tab_screenshots_fmt,
                        uiState.summary.totalCount,
                    ),
                    selected = activeTab == GallerySectionTab.SCREENSHOTS,
                    onClick = { activeTabName = GallerySectionTab.SCREENSHOTS.name },
                )
                MaaChoiceChip(
                    label = stringResource(
                        R.string.hd_stitch_tab_full_island_fmt,
                        hdStitches.size,
                    ),
                    selected = activeTab == GallerySectionTab.HD_STITCHES,
                    onClick = { activeTabName = GallerySectionTab.HD_STITCHES.name },
                )
            }

            // 多选 / 反选 / 批量增量导出工具栏
            if (selectionMode || isExporting || lastExportResult != null) {
                GalleryBatchExportToolbar(
                    selectedCount = selectedIds.size,
                    visibleCount = visibleIds.size,
                    incrementalExport = incrementalExport,
                    groupByAccountSubfolder = groupByAccountSubfolder,
                    isExporting = isExporting,
                    progress = exportProgress,
                    lastResult = lastExportResult,
                    onToggleIncremental = { incrementalExport = !incrementalExport },
                    onToggleGroupByAccount = { groupByAccountSubfolder = !groupByAccountSubfolder },
                    onSelectAll = { selectedIds = GallerySelectionHelper.selectAll(visibleIds) },
                    onInvertSelection = {
                        selectedIds = GallerySelectionHelper.invertSelection(selectedIds, visibleIds)
                    },
                    onClearSelection = { selectedIds = GallerySelectionHelper.clearSelection() },
                    onExport = {
                        val targets = if (activeTab == GallerySectionTab.HD_STITCHES) {
                            val chosen = if (selectedIds.isEmpty()) {
                                hdStitches
                            } else {
                                hdStitches.filter { it.canonicalPath in selectedIds }
                            }
                            chosen.map { GalleryExportEntry.fromHdStitch(it, currentAccountSubfolder) }
                        } else {
                            val chosen = if (selectedIds.isEmpty()) {
                                uiState.filteredItems
                            } else {
                                uiState.filteredItems.filter { it.canonicalPath in selectedIds }
                            }
                            chosen.map { GalleryExportEntry.fromScreenshot(it, currentAccountSubfolder) }
                        }
                        launchBatchExport(
                            entries = targets,
                            isStitch = activeTab == GallerySectionTab.HD_STITCHES,
                        )
                    },
                    onCancelExport = { exportJob?.cancel() },
                    onDismissResult = { lastExportResult = null },
                )
            }

            if (activeTab == GallerySectionTab.HD_STITCHES) {
                // 全岛高清拼图页签内容
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    MaaToneBadge(
                        text = stringResource(R.string.hd_stitch_count_total_fmt, hdStitches.size),
                        tone = MaaTheme.palette.info,
                    )
                    MaaToneBadge(
                        text = stringResource(R.string.hd_stitch_export_png_only_badge),
                        tone = MaaTheme.palette.success,
                    )
                }

                when {
                    hdStitchLoading && hdStitches.isEmpty() -> {
                        Box(
                            modifier = Modifier
                                .weight(1f)
                                .fillMaxWidth(),
                            contentAlignment = Alignment.Center,
                        ) {
                            CircularProgressIndicator()
                        }
                    }

                    hdStitches.isEmpty() -> {
                        Box(
                            modifier = Modifier
                                .weight(1f)
                                .fillMaxWidth(),
                            contentAlignment = Alignment.Center,
                        ) {
                            MaaEmptyState(
                                icon = Icons.Outlined.Map,
                                title = stringResource(R.string.hd_stitch_empty_title),
                                hint = stringResource(R.string.hd_stitch_empty_hint),
                            )
                        }
                    }

                    else -> {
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
                                items(hdStitches, key = { it.canonicalPath }) { stitch ->
                                    HdStitchThumbTile(
                                        item = stitch,
                                        thumbCache = thumbCache,
                                        selectionMode = selectionMode,
                                        selected = stitch.canonicalPath in selectedIds,
                                        onClick = {
                                            if (selectionMode) {
                                                selectedIds = GallerySelectionHelper.toggleSelection(
                                                    selectedIds,
                                                    stitch.canonicalPath,
                                                )
                                            } else {
                                                previewStitch = stitch
                                            }
                                        },
                                    )
                                }
                            }
                        }
                    }
                }
            } else {
                // 焕彩鱼获 / 奇迹盛宴截图页签（完整保留既有筛选与排序体验）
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
                                    selectionMode = selectionMode,
                                    selected = item.canonicalPath in selectedIds,
                                    onClick = {
                                        if (selectionMode) {
                                            selectedIds = GallerySelectionHelper.toggleSelection(
                                                selectedIds,
                                                item.canonicalPath,
                                            )
                                        } else {
                                            vm.openPreview(item)
                                        }
                                    },
                                )
                            }
                        }
                    }
                }
            }
        }
    }

    // 焕彩/盛宴截图预览灯箱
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

    // 全岛拼图 1:1 原始像素拖动缩放预览灯箱
    previewStitch?.let { stitch ->
        HdStitchLightboxDialog(
            item = stitch,
            onDismiss = { previewStitch = null },
            onExportSingle = {
                launchBatchExport(
                    entries = listOf(GalleryExportEntry.fromHdStitch(stitch, currentAccountSubfolder)),
                    isStitch = true,
                )
            },
            onShare = {
                val safeFile = hdStitchRepo.validateContainedImageFile(stitch.imageFile).getOrNull()
                if (safeFile == null || !shareScreenshotViaFileProvider(context, safeFile)) {
                    Toast.makeText(context, R.string.gallery_toast_share_failed, Toast.LENGTH_SHORT).show()
                }
            },
            onRequestDelete = { pendingDeleteStitch = stitch },
        )
    }

    // 删除单张截图确认弹窗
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
                                    selectedIds = selectedIds - target.canonicalPath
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

    // 删除单条全岛拼图确认弹窗
    pendingDeleteStitch?.let { target ->
        OpaqueTheme {
            AlertDialog(
                onDismissRequest = { pendingDeleteStitch = null },
                title = { Text(text = stringResource(R.string.hd_stitch_delete_confirm_title)) },
                text = {
                    Text(
                        text = stringResource(R.string.hd_stitch_delete_confirm_body_fmt, target.stitchId),
                    )
                },
                confirmButton = {
                    TextButton(
                        onClick = {
                            pendingDeleteStitch = null
                            scope.launch {
                                val res = withContext(MaaDispatchers.IO) {
                                    hdStitchRepo.deleteStitchSafely(target)
                                }
                                if (res.isSuccess) {
                                    thumbCache.remove(target.canonicalPath)
                                    selectedIds = selectedIds - target.canonicalPath
                                    if (previewStitch?.canonicalPath == target.canonicalPath) {
                                        previewStitch = null
                                    }
                                    hdStitches = hdStitches.filterNot { it.canonicalPath == target.canonicalPath }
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
                    TextButton(onClick = { pendingDeleteStitch = null }) {
                        Text(text = stringResource(R.string.dialog_cancel))
                    }
                },
            )
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun GalleryBatchExportToolbar(
    selectedCount: Int,
    visibleCount: Int,
    incrementalExport: Boolean,
    groupByAccountSubfolder: Boolean,
    isExporting: Boolean,
    progress: GalleryExportProgress?,
    lastResult: GalleryBatchExportResult?,
    onToggleIncremental: () -> Unit,
    onToggleGroupByAccount: () -> Unit,
    onSelectAll: () -> Unit,
    onInvertSelection: () -> Unit,
    onClearSelection: () -> Unit,
    onExport: () -> Unit,
    onCancelExport: () -> Unit,
    onDismissResult: () -> Unit,
) {
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(12.dp),
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        border = BorderStroke(
            MaaDesignTokens.Separator.thickness,
            MaterialTheme.colorScheme.outline.copy(alpha = 0.45f),
        ),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 10.dp, vertical = 8.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = stringResource(R.string.hd_stitch_batch_selected_fmt, selectedCount, visibleCount),
                    style = MaterialTheme.typography.labelMedium,
                    fontWeight = FontWeight.SemiBold,
                )
                Row(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                    TextButton(enabled = !isExporting && visibleCount > 0, onClick = onSelectAll) {
                        Text(text = stringResource(R.string.hd_stitch_batch_select_all))
                    }
                    TextButton(enabled = !isExporting && visibleCount > 0, onClick = onInvertSelection) {
                        Text(text = stringResource(R.string.hd_stitch_batch_invert))
                    }
                    TextButton(enabled = !isExporting && selectedCount > 0, onClick = onClearSelection) {
                        Text(text = stringResource(R.string.hd_stitch_batch_clear))
                    }
                }
            }

            FlowRow(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                MaaChoiceChip(
                    label = stringResource(R.string.hd_stitch_batch_incremental_chip),
                    selected = incrementalExport,
                    enabled = !isExporting,
                    onClick = onToggleIncremental,
                )
                MaaChoiceChip(
                    label = stringResource(R.string.hd_stitch_batch_account_group_chip),
                    selected = groupByAccountSubfolder,
                    enabled = !isExporting,
                    onClick = onToggleGroupByAccount,
                )
                if (isExporting) {
                    MaaOutlinedButton(onClick = onCancelExport) {
                        Text(text = stringResource(R.string.dialog_cancel))
                    }
                } else {
                    MaaOutlinedButton(
                        enabled = visibleCount > 0,
                        onClick = onExport,
                    ) {
                        Icon(
                            imageVector = MaaIcons.Export,
                            contentDescription = null,
                            modifier = Modifier.size(16.dp),
                        )
                        Spacer(modifier = Modifier.width(6.dp))
                        Text(
                            text = if (selectedCount > 0) {
                                stringResource(R.string.hd_stitch_batch_export_selected_fmt, selectedCount)
                            } else {
                                stringResource(R.string.hd_stitch_batch_export_all_fmt, visibleCount)
                            },
                        )
                    }
                }
            }

            if (isExporting && progress != null && progress.total > 0) {
                LinearProgressIndicator(
                    progress = { progress.processed.toFloat() / progress.total.toFloat() },
                    modifier = Modifier.fillMaxWidth(),
                )
                Text(
                    text = stringResource(
                        R.string.hd_stitch_batch_progress_fmt,
                        progress.processed,
                        progress.total,
                        progress.exported,
                        progress.skipped,
                    ),
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }

            if (!isExporting && lastResult != null) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        text = if (lastResult.cancelled) {
                            stringResource(R.string.hd_stitch_batch_cancelled)
                        } else {
                            stringResource(
                                R.string.hd_stitch_batch_done_fmt,
                                lastResult.exported,
                                lastResult.skipped,
                                lastResult.failed,
                            )
                        },
                        style = MaterialTheme.typography.labelSmall,
                        color = if (lastResult.failed > 0) {
                            MaterialTheme.colorScheme.error
                        } else {
                            MaaTheme.palette.success.content
                        },
                        modifier = Modifier.weight(1f),
                    )
                    IconButton(onClick = onDismissResult, modifier = Modifier.size(24.dp)) {
                        Icon(
                            imageVector = Icons.Outlined.Close,
                            contentDescription = stringResource(R.string.common_close),
                            modifier = Modifier.size(16.dp),
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun SelectionCheckOverlay(
    selected: Boolean,
    modifier: Modifier = Modifier,
) {
    Surface(
        modifier = modifier.size(24.dp),
        shape = CircleShape,
        color = if (selected) {
            MaterialTheme.colorScheme.primary
        } else {
            Color.Black.copy(alpha = 0.45f)
        },
        border = BorderStroke(1.5.dp, Color.White),
    ) {
        if (selected) {
            Box(contentAlignment = Alignment.Center) {
                Icon(
                    imageVector = Icons.Outlined.Check,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onPrimary,
                    modifier = Modifier.size(15.dp),
                )
            }
        }
    }
}

@Composable
private fun HdStitchThumbTile(
    item: HdStitchItem,
    thumbCache: LruCache<String, ImageBitmap>,
    selectionMode: Boolean,
    selected: Boolean,
    onClick: () -> Unit,
) {
    val shape = RoundedCornerShape(MaaTheme.style.radii.card)
    var bitmap by remember(item.canonicalPath) { mutableStateOf(thumbCache.get(item.canonicalPath)) }
    var failed by remember(item.canonicalPath) { mutableStateOf(false) }

    LaunchedEffect(item.canonicalPath) {
        if (bitmap != null) return@LaunchedEffect
        val decoded = withContext(MaaDispatchers.IO) {
            decodeSampledBitmap(item.imageFile, THUMB_MAX_DIM_PX)
        }
        if (decoded != null) {
            thumbCache.put(item.canonicalPath, decoded)
            bitmap = decoded
        } else {
            failed = true
        }
    }

    val timeLabel = remember(item.createdAtMs) {
        runCatching {
            Instant.ofEpochMilli(item.createdAtMs)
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
        border = BorderStroke(
            width = if (selected) 2.dp else 1.dp,
            color = if (selected) {
                MaterialTheme.colorScheme.primary
            } else {
                MaterialTheme.colorScheme.outline.copy(alpha = 0.35f)
            },
        ),
    ) {
        Column {
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .aspectRatio(4f / 3f)
                    .background(MaterialTheme.colorScheme.surfaceVariant),
                contentAlignment = Alignment.Center,
            ) {
                when {
                    bitmap != null -> Image(
                        bitmap = bitmap!!,
                        contentDescription = item.stitchId,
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
                if (selectionMode) {
                    SelectionCheckOverlay(
                        selected = selected,
                        modifier = Modifier
                            .align(Alignment.TopEnd)
                            .padding(6.dp),
                    )
                }
            }
            Column(
                modifier = Modifier.padding(horizontal = 8.dp, vertical = 6.dp),
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        text = stringResource(hdStitchModeLabelRes(item.mode)),
                        style = MaterialTheme.typography.labelMedium,
                        fontWeight = FontWeight.SemiBold,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = "${item.width}x${item.height}",
                        style = MaterialTheme.typography.labelSmall.copy(
                            fontFeatureSettings = "tnum",
                            fontFamily = FontFamily.Monospace,
                        ),
                        color = MaterialTheme.colorScheme.primary,
                        maxLines = 1,
                    )
                }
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

/**
 * 全岛高清拼图 `1:1` 原始像素拖动缩放灯箱（对齐 PR #1896）：
 * - 默认居中自适应整图，点击顶部「1:1 / 适应」按钮或双击画面可在自适应与 `1:1` 真实像素细节间切换；
 * - 支持双指缩放与平滑拖动，边界严格钳位防移出视野。
 */
@Composable
private fun HdStitchLightboxDialog(
    item: HdStitchItem,
    onDismiss: () -> Unit,
    onExportSingle: () -> Unit,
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
            decodeSampledBitmap(item.imageFile, HD_STITCH_ONE_TO_ONE_MAX_DIM_PX)
        }
        if (decoded != null) {
            fullBitmap = decoded
        } else {
            failed = true
        }
    }

    // 计算当前容器下将 ContentScale.Fit 画面放大至真实 1:1 像素所需的倍率。
    val oneToOneScale = remember(fullBitmap, boxSize) {
        val bmp = fullBitmap ?: return@remember 2.5f
        if (boxSize.width <= 0 || boxSize.height <= 0) return@remember 2.5f
        val fitScale = min(
            boxSize.width.toFloat() / bmp.width.toFloat(),
            boxSize.height.toFloat() / bmp.height.toFloat(),
        ).coerceAtLeast(0.05f)
        (1f / fitScale).coerceIn(1f, 8f)
    }
    val maxZoom = max(6f, oneToOneScale * 2f)
    val isOneToOneActive = scale >= oneToOneScale * 0.92f

    fun clampOffset(raw: Offset, targetScale: Float): Offset {
        val bmp = fullBitmap ?: return Offset.Zero
        if (boxSize.width <= 0 || boxSize.height <= 0 || targetScale <= 1.01f) return Offset.Zero
        val fitScale = min(
            boxSize.width.toFloat() / bmp.width.toFloat(),
            boxSize.height.toFloat() / bmp.height.toFloat(),
        )
        val scaledW = bmp.width * fitScale * targetScale
        val scaledH = bmp.height * fitScale * targetScale
        val maxX = max(0f, (scaledW - boxSize.width) * 0.5f)
        val maxY = max(0f, (scaledH - boxSize.height) * 0.5f)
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
                    .onSizeChanged { boxSize = it }
                    .pointerInput(item.canonicalPath, maxZoom) {
                        detectTransformGestures { _, pan, zoom, _ ->
                            val nextScale = (scale * zoom).coerceIn(1f, maxZoom)
                            scale = nextScale
                            offset = clampOffset(offset + pan, nextScale)
                        }
                    }
                    .pointerInput(item.canonicalPath, oneToOneScale) {
                        detectTapGestures(
                            onDoubleTap = {
                                if (scale > 1.05f) {
                                    scale = 1f
                                    offset = Offset.Zero
                                } else {
                                    scale = oneToOneScale
                                    offset = Offset.Zero
                                }
                            },
                        )
                    },
                contentAlignment = Alignment.Center,
            ) {
                when {
                    fullBitmap != null -> Image(
                        bitmap = fullBitmap!!,
                        contentDescription = item.stitchId,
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

            // 顶部信息与 1:1 切换 / 导出 / 分享 / 删除操作栏
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .align(Alignment.TopCenter)
                    .background(Color.Black.copy(alpha = 0.62f))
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
                        text = "${stringResource(hdStitchModeLabelRes(item.mode))} · ${item.width}x${item.height}",
                        style = MaterialTheme.typography.titleSmall,
                        color = Color.White,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = stringResource(
                            R.string.hd_stitch_preview_meta_fmt,
                            item.stitchedCount,
                            String.format(Locale.US, "%.2f", item.medianResidualPx),
                            formatFileSize(item.fileSizeBytes),
                        ),
                        style = MaterialTheme.typography.labelSmall,
                        color = Color.White.copy(alpha = 0.80f),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                Surface(
                    onClick = {
                        if (isOneToOneActive) {
                            scale = 1f
                            offset = Offset.Zero
                        } else {
                            scale = oneToOneScale
                            offset = Offset.Zero
                        }
                    },
                    shape = RoundedCornerShape(999.dp),
                    color = if (isOneToOneActive) {
                        MaterialTheme.colorScheme.primary
                    } else {
                        Color.White.copy(alpha = 0.16f)
                    },
                ) {
                    Text(
                        text = stringResource(
                            if (isOneToOneActive) R.string.hd_stitch_zoom_fit else R.string.hd_stitch_zoom_one_to_one,
                        ),
                        style = MaterialTheme.typography.labelMedium,
                        fontWeight = FontWeight.Bold,
                        color = Color.White,
                        modifier = Modifier.padding(horizontal = 10.dp, vertical = 5.dp),
                    )
                }
                IconButton(onClick = onExportSingle) {
                    Icon(
                        imageVector = MaaIcons.Export,
                        contentDescription = stringResource(R.string.hd_stitch_action_export_single),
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

            // 底部 1:1 拖动提示条
            Text(
                text = stringResource(
                    R.string.hd_stitch_preview_zoom_hint_fmt,
                    (scale / oneToOneScale * 100f).roundToInt().coerceAtLeast(1),
                ),
                style = MaterialTheme.typography.labelSmall,
                color = Color.White.copy(alpha = 0.80f),
                modifier = Modifier
                    .align(Alignment.BottomCenter)
                    .padding(bottom = 16.dp)
                    .clip(RoundedCornerShape(999.dp))
                    .background(Color.Black.copy(alpha = 0.55f))
                    .padding(horizontal = 12.dp, vertical = 5.dp),
            )
        }
    }
}

@Composable
private fun GalleryThumbTile(
    item: LocalScreenshotItem,
    thumbCache: LruCache<String, ImageBitmap>,
    selectionMode: Boolean,
    selected: Boolean,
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
        border = BorderStroke(
            width = if (selected) 2.dp else 1.dp,
            color = if (selected) {
                MaterialTheme.colorScheme.primary
            } else {
                MaterialTheme.colorScheme.outline.copy(alpha = 0.35f)
            },
        ),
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
                if (selectionMode) {
                    SelectionCheckOverlay(
                        selected = selected,
                        modifier = Modifier
                            .align(Alignment.TopEnd)
                            .padding(6.dp),
                    )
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
private fun hdStitchModeLabelRes(mode: String): Int = when (mode.lowercase(Locale.ROOT)) {
    HdStitchManifest.MODE_PLANAR_GRID -> R.string.hd_stitch_mode_planar_grid
    else -> R.string.hd_stitch_mode_hd_drag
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
