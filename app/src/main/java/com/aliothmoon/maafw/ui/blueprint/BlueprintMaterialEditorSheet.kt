package com.aliothmoon.maafw.ui.blueprint

import android.content.ActivityNotFoundException
import android.content.Context
import android.content.Intent
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.net.Uri
import android.provider.OpenableColumns
import android.widget.Toast
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.core.content.FileProvider
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectDragGestures
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.gestures.detectTransformGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.LazyRow
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items as gridItems
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.Redo
import androidx.compose.material.icons.automirrored.outlined.Undo
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material.icons.outlined.Brush
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.CleaningServices
import androidx.compose.material.icons.outlined.Clear
import androidx.compose.material.icons.outlined.ColorLens
import androidx.compose.material.icons.outlined.DeleteSweep
import androidx.compose.material.icons.outlined.FileDownload
import androidx.compose.material.icons.outlined.GridView
import androidx.compose.material.icons.outlined.Image
import androidx.compose.material.icons.outlined.Link
import androidx.compose.material.icons.outlined.LinkOff
import androidx.compose.material.icons.outlined.LocationOn
import androidx.compose.material.icons.outlined.OpenWith
import androidx.compose.material.icons.outlined.Refresh
import androidx.compose.material.icons.outlined.Save
import androidx.compose.material.icons.outlined.Share
import androidx.compose.material.icons.outlined.SwapHoriz
import androidx.compose.material.icons.outlined.Tune
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Checkbox
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.drawscope.clipRect
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.blueprint.BlueprintDocument
import com.aliothmoon.maafw.blueprint.BlueprintEditHistory
import com.aliothmoon.maafw.blueprint.BlueprintMaterialCatalog
import com.aliothmoon.maafw.blueprint.BlueprintMaterialReplacer
import com.aliothmoon.maafw.blueprint.BlueprintMaterialSummaryItem
import com.aliothmoon.maafw.blueprint.BlueprintPackImportResult
import com.aliothmoon.maafw.blueprint.BlueprintPackMeta
import com.aliothmoon.maafw.blueprint.BlueprintPackSource
import com.aliothmoon.maafw.blueprint.BlueprintPackStore
import com.aliothmoon.maafw.blueprint.BlueprintPaletteMatcher
import com.aliothmoon.maafw.blueprint.LockedDimensionAxis
import com.aliothmoon.maafw.blueprint.MaterialReplacementOutcome
import com.aliothmoon.maafw.blueprint.PaletteDistanceMetric
import com.aliothmoon.maafw.blueprint.PaletteMatchConfig
import com.aliothmoon.maafw.blueprint.PaletteMatchMode
import com.aliothmoon.maafw.blueprint.PaletteMatchResult
import com.aliothmoon.maafw.blueprint.RoadMaterialSpec
import com.aliothmoon.maafw.blueprint.RoadStampSpec
import com.aliothmoon.maafw.blueprint.TileArtCsvFormat
import com.aliothmoon.maafw.blueprint.TileArtCsvLabels
import com.aliothmoon.maafw.blueprint.TileArtExporter
import com.aliothmoon.maafw.blueprint.TileArtPngOptions
import com.aliothmoon.maafw.blueprint.TileArtRenderMode
import com.aliothmoon.maafw.blueprint.WorldCell
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaModalSheet
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSheetHeader
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File
import java.util.Locale
import kotlin.math.floor
import kotlin.math.max
import kotlin.math.min

private enum class BlueprintCanvasTool {
    PAN_ZOOM,
    BRUSH_1X1,
    BRUSH_3X3,
    ERASER,
}

private data class CanvasCellVisual(
    val materialId: String,
    val stampId: String?,
)

private data class BlueprintCanvasBounds(
    val minGx: Int,
    val maxGx: Int,
    val minGz: Int,
    val maxGz: Int,
    val cellMap: Map<WorldCell, CanvasCellVisual>,
    val protectedSet: Set<WorldCell>,
    val brush3x3Count: Int,
    val brush1x1Count: Int,
) {
    val gridWidth: Int get() = (maxGx - minGx + 1).coerceAtLeast(1)
    val gridHeight: Int get() = (maxGz - minGz + 1).coerceAtLeast(1)
}

private data class DecodedImageBuffer(
    val fileName: String,
    val width: Int,
    val height: Int,
    val argbPixels: IntArray,
)

private data class EditorBanner(
    val message: String,
    val isError: Boolean,
)

private fun isChineseLocale(): Boolean =
    Locale.getDefault().language.startsWith("zh", ignoreCase = true)

private fun RoadMaterialSpec.localizedName(): String =
    if (isChineseLocale()) nameZh else nameEn

private fun BlueprintMaterialSummaryItem.localizedName(): String =
    if (isChineseLocale()) nameZh else nameEn

@Composable
private fun colorGroupLabel(group: String): String = when (group.lowercase(Locale.ROOT)) {
    "sand" -> stringResource(R.string.blueprint_color_group_sand)
    "earth" -> stringResource(R.string.blueprint_color_group_earth)
    "wood" -> stringResource(R.string.blueprint_color_group_wood)
    "cream" -> stringResource(R.string.blueprint_color_group_cream)
    "yellow" -> stringResource(R.string.blueprint_color_group_yellow)
    "terracotta" -> stringResource(R.string.blueprint_color_group_terracotta)
    "red" -> stringResource(R.string.blueprint_color_group_red)
    "pink" -> stringResource(R.string.blueprint_color_group_pink)
    "green" -> stringResource(R.string.blueprint_color_group_green)
    "cyan" -> stringResource(R.string.blueprint_color_group_cyan)
    "blue" -> stringResource(R.string.blueprint_color_group_blue)
    "stone" -> stringResource(R.string.blueprint_color_group_stone)
    "dark" -> stringResource(R.string.blueprint_color_group_dark)
    else -> stringResource(R.string.blueprint_color_group_custom)
}

private fun extractCanvasBounds(document: BlueprintDocument): BlueprintCanvasBounds {
    val cells = LinkedHashMap<WorldCell, CanvasCellVisual>()
    val protectedSet = HashSet<WorldCell>()
    var minGx = Int.MAX_VALUE
    var maxGx = Int.MIN_VALUE
    var minGz = Int.MAX_VALUE
    var maxGz = Int.MIN_VALUE
    var b3 = 0
    var b1 = 0

    for (t in document.targets) {
        val mat = t.set.materialId?.takeIf { it.isNotBlank() } ?: continue
        val footprint = t.footprintCells()
        if (t.width == 3 && t.height == 3 && t.set.brushSize == 3) {
            b3++
        } else {
            b1 += footprint.size
        }
        for (wc in footprint) {
            cells[wc] = CanvasCellVisual(materialId = mat, stampId = t.set.stampId)
            if (wc.gx < minGx) minGx = wc.gx
            if (wc.gx > maxGx) maxGx = wc.gx
            if (wc.gz < minGz) minGz = wc.gz
            if (wc.gz > maxGz) maxGz = wc.gz
        }
    }
    for (zone in document.protectedZones) {
        for (dx in 0 until zone.width) {
            for (dz in 0 until zone.height) {
                val wc = WorldCell(zone.gx + dx, zone.gz + dz)
                protectedSet += wc
                if (wc.gx < minGx) minGx = wc.gx
                if (wc.gx > maxGx) maxGx = wc.gx
                if (wc.gz < minGz) minGz = wc.gz
                if (wc.gz > maxGz) maxGz = wc.gz
            }
        }
    }
    if (minGx > maxGx) {
        minGx = 400
        maxGx = 411
        minGz = 200
        maxGz = 211
    } else {
        // 四周保留 1 格余量，方便用画笔向外扩边并至少保持 8×8 可视视口。
        minGx -= 1
        maxGx += 1
        minGz -= 1
        maxGz += 1
        val w = maxGx - minGx + 1
        val h = maxGz - minGz + 1
        if (w < 8) maxGx += (8 - w)
        if (h < 8) maxGz += (8 - h)
    }

    return BlueprintCanvasBounds(
        minGx = minGx,
        maxGx = maxGx,
        minGz = minGz,
        maxGz = maxGz,
        cellMap = cells,
        protectedSet = protectedSet,
        brush3x3Count = b3,
        brush1x1Count = b1,
    )
}

/**
 * 星球蓝图可视化网格画布与一键替换材质底部弹窗。
 *
 * 能力覆盖：
 * - 日光渲染预览色 / 匹配原色双模式可视化画布（支持缩放平移、1×1/3×3 笔刷涂抹、橡皮擦、KEEP 保护区可视化与防误改）；
 * - 实时材质用量统计 + 点击材质芯片高亮对应格位；
 * - 3 种一键材质替换模式：单材质全图一键替换/清除、按色系批量替换、勾选已解锁材质后按 ΔE2000 自动映射替换；
 * - 50 步不可变撤销/重做历史栈与原子保存回蓝图包。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun BlueprintMaterialEditorSheet(
    packId: String,
    packStore: BlueprintPackStore,
    onDismiss: () -> Unit,
    onSaved: (BlueprintPackMeta) -> Unit,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()

    var loading by remember { mutableStateOf(true) }
    var saving by remember { mutableStateOf(false) }
    var packMeta by remember { mutableStateOf<BlueprintPackMeta?>(null) }
    var wasActive by remember { mutableStateOf(false) }
    var catalog by remember { mutableStateOf(BlueprintMaterialCatalog.builtInMaterials) }
    var stamps by remember { mutableStateOf(BlueprintMaterialCatalog.builtInStamps) }
    var history by remember { mutableStateOf<BlueprintEditHistory?>(null) }
    var docVersion by remember { mutableIntStateOf(0) }
    var dirty by remember { mutableStateOf(false) }
    var banner by remember { mutableStateOf<EditorBanner?>(null) }

    var activeTool by remember { mutableStateOf(BlueprintCanvasTool.PAN_ZOOM) }
    var daylightPreview by remember { mutableStateOf(true) }
    var brushMaterialId by remember { mutableStateOf(BlueprintMaterialCatalog.builtInMaterials.first().id) }
    var highlightedMaterialIds by remember { mutableStateOf<Set<String>>(emptySet()) }
    var canvasScale by remember { mutableFloatStateOf(1f) }
    var canvasPan by remember { mutableStateOf(Offset.Zero) }
    var exporting by remember { mutableStateOf(false) }

    // 弹窗状态：源材质一键替换 / 画笔材质选择 / 色系批量替换 / 已解锁材质自动映射
    var replaceSourceItem by remember { mutableStateOf<BlueprintMaterialSummaryItem?>(null) }
    var showBrushPicker by remember { mutableStateOf(false) }
    var showGroupSelector by remember { mutableStateOf(false) }
    var replaceGroupTarget by remember { mutableStateOf<String?>(null) }
    var showUnlockedAutoMap by remember { mutableStateOf(false) }
    var showMapLocationPicker by remember { mutableStateOf(false) }

    // SAF 导出 launcher 必须在组合顶层无条件注册
    val editorExportPngLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.CreateDocument("image/png"),
    ) { uri ->
        val doc = history?.current ?: return@rememberLauncherForActivityResult
        if (uri == null) return@rememberLauncherForActivityResult
        exporting = true
        banner = null
        val snapHighlights = highlightedMaterialIds
        val snapDaylight = daylightPreview
        val snapTitle = packMeta?.name.orEmpty()
        val snapCatalog = catalog
        val snapStamps = stamps
        scope.launch {
            try {
                val artifact = withContext(MaaDispatchers.Default) {
                    TileArtExporter.exportPlanPng(
                        document = doc,
                        options = TileArtPngOptions(
                            mode = TileArtRenderMode.CONSTRUCTION_PLAN,
                            daylightPreview = snapDaylight,
                            highlightedMaterialIds = snapHighlights,
                            title = snapTitle,
                        ),
                        catalog = snapCatalog,
                        stamps = snapStamps,
                    )
                }
                withContext(MaaDispatchers.IO) {
                    writeBytesToUri(context, uri, artifact.pngBytes)
                }
                banner = EditorBanner(
                    message = context.getString(R.string.tileart_exp_export_png_saved, artifact.widthPx, artifact.heightPx),
                    isError = false,
                )
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                banner = EditorBanner(
                    message = context.getString(R.string.tileart_exp_export_failed, e.message ?: e.javaClass.simpleName),
                    isError = true,
                )
            } finally {
                exporting = false
            }
        }
    }

    val editorExportCsvLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.CreateDocument("text/csv"),
    ) { uri ->
        val doc = history?.current ?: return@rememberLauncherForActivityResult
        if (uri == null) return@rememberLauncherForActivityResult
        exporting = true
        banner = null
        val snapCatalog = catalog
        val snapStamps = stamps
        val csvLabels = buildLocalizedCsvLabels(context)
        scope.launch {
            try {
                val snapshot = withContext(MaaDispatchers.Default) { TileArtExporter.fromDocument(doc) }
                val csvText = withContext(MaaDispatchers.Default) {
                    TileArtExporter.exportCsv(
                        snapshot = snapshot,
                        format = TileArtCsvFormat.ROW_LIST,
                        catalog = snapCatalog,
                        stamps = snapStamps,
                        labels = csvLabels,
                    )
                }
                withContext(MaaDispatchers.IO) {
                    writeBytesToUri(context, uri, csvText.toByteArray(Charsets.UTF_8))
                }
                banner = EditorBanner(
                    message = context.getString(R.string.tileart_exp_export_csv_saved, snapshot.cells.size),
                    isError = false,
                )
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                banner = EditorBanner(
                    message = context.getString(R.string.tileart_exp_export_failed, e.message ?: e.javaClass.simpleName),
                    isError = true,
                )
            } finally {
                exporting = false
            }
        }
    }

    LaunchedEffect(packId, packStore) {
        loading = true
        val loaded = withContext(MaaDispatchers.IO) {
            val piRoot = packStore.blueprintsRootOrNull()?.parentFile?.parentFile
            val catDoc = BlueprintMaterialCatalog.loadFromPiRootOrDefault(piRoot)
            val pack = packStore.loadPack(packId)
            val active = packStore.getActivePackId() == packId
            Triple(catDoc, pack, active)
        }
        catalog = loaded.first.materials.ifEmpty { BlueprintMaterialCatalog.builtInMaterials }
        stamps = loaded.first.stamps.ifEmpty { BlueprintMaterialCatalog.builtInStamps }
        val pack = loaded.second
        wasActive = loaded.third
        if (pack != null) {
            packMeta = pack.meta
            history = BlueprintEditHistory(pack.document)
            val firstUsed = BlueprintMaterialReplacer.summarizeMaterials(pack.document, catalog).firstOrNull()?.materialId
            if (firstUsed != null) {
                brushMaterialId = firstUsed
            }
        }
        loading = false
    }

    val currentDoc = remember(history, docVersion) { history?.current }
    val summaryItems = remember(currentDoc, catalog) {
        currentDoc?.let { BlueprintMaterialReplacer.summarizeMaterials(it, catalog) }.orEmpty()
    }
    val bounds = remember(currentDoc) { currentDoc?.let { extractCanvasBounds(it) } }
    val materialById = remember(catalog) { catalog.associateBy { it.id } }
    val stampById = remember(stamps) { stamps.associateBy { it.id } }

    fun applyOutcome(outcome: MaterialReplacementOutcome, showNotice: Boolean) {
        val h = history ?: return
        if (outcome.replacedCellCount > 0) {
            h.push(outcome.document)
            docVersion++
            dirty = true
            if (showNotice) {
                banner = EditorBanner(
                    message = context.getString(
                        R.string.blueprint_editor_replace_result,
                        outcome.replacedCellCount,
                        outcome.skippedProtectedCount,
                        outcome.packed3x3Before,
                        outcome.packed3x3After,
                        outcome.packed1x1Before,
                        outcome.packed1x1After,
                    ),
                    isError = false,
                )
            }
        } else if (showNotice) {
            banner = EditorBanner(
                message = context.getString(R.string.blueprint_editor_replace_noop),
                isError = false,
            )
        }
    }

    fun paintAt(cell: WorldCell) {
        val doc = history?.current ?: return
        val cellsToPaint = when (activeTool) {
            BlueprintCanvasTool.BRUSH_1X1, BlueprintCanvasTool.ERASER -> listOf(cell)
            BlueprintCanvasTool.BRUSH_3X3 -> buildList(9) {
                for (dx in -1..1) {
                    for (dz in -1..1) {
                        add(WorldCell(cell.gx + dx, cell.gz + dz))
                    }
                }
            }
            BlueprintCanvasTool.PAN_ZOOM -> return
        }
        val targetMat = if (activeTool == BlueprintCanvasTool.ERASER) null else brushMaterialId
        val outcome = BlueprintMaterialReplacer.paintCells(
            document = doc,
            cellsToPaint = cellsToPaint,
            materialId = targetMat,
            respectProtected = true,
            recompile3x3 = true,
            catalog = catalog,
        )
        applyOutcome(outcome, showNotice = false)
    }

    MaaModalSheet(onDismiss = onDismiss) { sheetModifier ->
        Column(
            modifier = sheetModifier,
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
        ) {
            MaaSheetHeader(
                title = stringResource(R.string.blueprint_editor_title),
                onClose = onDismiss,
            )

            when {
                loading -> Box(
                    modifier = Modifier
                        .weight(1f)
                        .fillMaxWidth(),
                    contentAlignment = Alignment.Center,
                ) {
                    CircularProgressIndicator()
                }

                currentDoc == null || packMeta == null || bounds == null -> Box(
                    modifier = Modifier
                        .weight(1f)
                        .fillMaxWidth(),
                    contentAlignment = Alignment.Center,
                ) {
                    Text(
                        text = stringResource(R.string.blueprint_editor_load_failed),
                        color = MaterialTheme.colorScheme.error,
                    )
                }

                else -> {
                    val meta = packMeta!!
                    val h = history!!

                    // 标题行：名称 + 未保存状态 + 撤销/重做 + 保存按钮
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        Column(modifier = Modifier.weight(1f)) {
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                            ) {
                                Text(
                                    text = meta.name,
                                    style = MaterialTheme.typography.titleSmall,
                                    fontWeight = FontWeight.SemiBold,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                )
                                if (dirty) {
                                    Surface(
                                        shape = RoundedCornerShape(999.dp),
                                        color = MaaTheme.palette.warning.container,
                                    ) {
                                        Text(
                                            text = stringResource(R.string.blueprint_editor_unsaved),
                                            style = MaterialTheme.typography.labelSmall,
                                            color = MaaTheme.palette.warning.content,
                                            modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
                                        )
                                    }
                                }
                            }
                            Text(
                                text = stringResource(
                                    R.string.blueprint_editor_canvas_stats,
                                    bounds.gridWidth,
                                    bounds.gridHeight,
                                    bounds.cellMap.size,
                                    bounds.brush3x3Count,
                                    bounds.brush1x1Count,
                                    bounds.protectedSet.size,
                                ),
                                style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                        IconButton(
                            enabled = h.canUndo,
                            onClick = {
                                if (h.undo() != null) {
                                    docVersion++
                                    dirty = true
                                }
                            },
                        ) {
                            Icon(
                                imageVector = Icons.AutoMirrored.Outlined.Undo,
                                contentDescription = stringResource(R.string.blueprint_editor_undo),
                            )
                        }
                        IconButton(
                            enabled = h.canRedo,
                            onClick = {
                                if (h.redo() != null) {
                                    docVersion++
                                    dirty = true
                                }
                            },
                        ) {
                            Icon(
                                imageVector = Icons.AutoMirrored.Outlined.Redo,
                                contentDescription = stringResource(R.string.blueprint_editor_redo),
                            )
                        }
                        MaaButton(
                            enabled = dirty && !saving,
                            onClick = {
                                saving = true
                                banner = null
                                val docToSave = h.current
                                scope.launch {
                                    val result = withContext(MaaDispatchers.IO) {
                                        packStore.saveDocument(
                                            document = docToSave,
                                            name = meta.name,
                                            source = meta.source,
                                            packIdOverride = meta.packId,
                                            activate = wasActive,
                                            description = meta.description,
                                        )
                                    }
                                    saving = false
                                    when (result) {
                                        is BlueprintPackImportResult.Success -> {
                                            packMeta = result.meta
                                            dirty = false
                                            banner = EditorBanner(
                                                message = context.getString(
                                                    R.string.blueprint_editor_saved,
                                                    result.meta.name,
                                                    result.meta.cellCount,
                                                ),
                                                isError = false,
                                            )
                                            onSaved(result.meta)
                                        }

                                        is BlueprintPackImportResult.Failure -> {
                                            banner = EditorBanner(
                                                message = context.getString(
                                                    R.string.blueprint_editor_save_failed,
                                                    result.message,
                                                ),
                                                isError = true,
                                            )
                                        }
                                    }
                                }
                            },
                        ) {
                            if (saving) {
                                CircularProgressIndicator(
                                    modifier = Modifier.size(14.dp),
                                    strokeWidth = 2.dp,
                                    color = MaterialTheme.colorScheme.onPrimary,
                                )
                            } else {
                                Icon(
                                    imageVector = Icons.Outlined.Save,
                                    contentDescription = null,
                                    modifier = Modifier.size(16.dp),
                                )
                            }
                            Spacer(modifier = Modifier.width(4.dp))
                            Text(
                                text = stringResource(
                                    if (saving) R.string.blueprint_editor_saving else R.string.blueprint_editor_save,
                                ),
                                maxLines = 1,
                            )
                        }
                    }

                    banner?.let { notice ->
                        Surface(
                            modifier = Modifier.fillMaxWidth(),
                            shape = RoundedCornerShape(8.dp),
                            color = if (notice.isError) {
                                MaterialTheme.colorScheme.errorContainer
                            } else {
                                MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.65f)
                            },
                        ) {
                            Text(
                                text = notice.message,
                                style = MaterialTheme.typography.bodySmall,
                                color = if (notice.isError) {
                                    MaterialTheme.colorScheme.onErrorContainer
                                } else {
                                    MaterialTheme.colorScheme.onPrimaryContainer
                                },
                                modifier = Modifier.padding(horizontal = 10.dp, vertical = 6.dp),
                            )
                        }
                    }

                    // 工具切换行：浏览缩放 / 1×1 / 3×3 / 橡皮擦 + 日光/匹配色切换
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        MaaChoiceChip(
                            label = stringResource(R.string.blueprint_editor_tool_pan),
                            selected = activeTool == BlueprintCanvasTool.PAN_ZOOM,
                            onClick = { activeTool = BlueprintCanvasTool.PAN_ZOOM },
                            leading = {
                                Icon(Icons.Outlined.OpenWith, contentDescription = null, modifier = Modifier.size(14.dp))
                            },
                        )
                        MaaChoiceChip(
                            label = stringResource(R.string.blueprint_editor_tool_brush1),
                            selected = activeTool == BlueprintCanvasTool.BRUSH_1X1,
                            onClick = { activeTool = BlueprintCanvasTool.BRUSH_1X1 },
                            leading = {
                                Icon(Icons.Outlined.Brush, contentDescription = null, modifier = Modifier.size(14.dp))
                            },
                        )
                        MaaChoiceChip(
                            label = stringResource(R.string.blueprint_editor_tool_brush3),
                            selected = activeTool == BlueprintCanvasTool.BRUSH_3X3,
                            onClick = { activeTool = BlueprintCanvasTool.BRUSH_3X3 },
                            leading = {
                                Icon(Icons.Outlined.GridView, contentDescription = null, modifier = Modifier.size(14.dp))
                            },
                        )
                        MaaChoiceChip(
                            label = stringResource(R.string.blueprint_editor_tool_eraser),
                            selected = activeTool == BlueprintCanvasTool.ERASER,
                            onClick = { activeTool = BlueprintCanvasTool.ERASER },
                            leading = {
                                Icon(Icons.Outlined.CleaningServices, contentDescription = null, modifier = Modifier.size(14.dp))
                            },
                        )
                        MaaChoiceChip(
                            label = stringResource(
                                if (daylightPreview) R.string.blueprint_editor_preview_daylight
                                else R.string.blueprint_editor_preview_match,
                            ),
                            selected = daylightPreview,
                            onClick = { daylightPreview = !daylightPreview },
                            leading = {
                                Icon(Icons.Outlined.ColorLens, contentDescription = null, modifier = Modifier.size(14.dp))
                            },
                        )
                    }

                    if (activeTool == BlueprintCanvasTool.BRUSH_1X1 || activeTool == BlueprintCanvasTool.BRUSH_3X3) {
                        val activeBrushSpec = materialById[brushMaterialId] ?: catalog.first()
                        Surface(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clip(RoundedCornerShape(8.dp))
                                .clickable { showBrushPicker = true },
                            color = MaterialTheme.colorScheme.surfaceContainerLow,
                            border = BorderStroke(MaaDesignTokens.Separator.thickness, MaterialTheme.colorScheme.outlineVariant),
                        ) {
                            Row(
                                modifier = Modifier.padding(horizontal = 10.dp, vertical = 6.dp),
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(8.dp),
                            ) {
                                MaterialSwatchBox(
                                    primaryArgb = if (daylightPreview) activeBrushSpec.previewArgb() else activeBrushSpec.matchArgb(),
                                    secondaryArgb = activeBrushSpec.matchArgb(),
                                    sizeDp = 18,
                                )
                                Text(
                                    text = stringResource(
                                        R.string.blueprint_editor_brush_current,
                                        activeBrushSpec.localizedName(),
                                    ),
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurface,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                    modifier = Modifier.weight(1f),
                                )
                            }
                        }
                    }

                    // 响应式工作区：横屏宽屏左右双栏（左画布 / 右操作与材质清单），竖屏自适应上下排布
                    val canvasPane: @Composable (Modifier) -> Unit = { paneMod ->
                        Box(
                            modifier = paneMod
                                .clip(RoundedCornerShape(MaaTheme.style.radii.card))
                                .border(
                                    width = MaaDesignTokens.Separator.thickness,
                                    color = MaterialTheme.colorScheme.outline,
                                    shape = RoundedCornerShape(MaaTheme.style.radii.card),
                                ),
                        ) {
                            BlueprintRoadCanvas(
                                bounds = bounds,
                                materialById = materialById,
                                stampById = stampById,
                                daylightPreview = daylightPreview,
                                highlightedMaterialIds = highlightedMaterialIds,
                                interactiveTool = activeTool,
                                scale = canvasScale,
                                pan = canvasPan,
                                onTransform = { zoomDelta, panDelta ->
                                    canvasScale = (canvasScale * zoomDelta).coerceIn(0.6f, 6f)
                                    canvasPan = Offset(canvasPan.x + panDelta.x, canvasPan.y + panDelta.y)
                                },
                                onPaintCell = { cell -> paintAt(cell) },
                                modifier = Modifier.fillMaxSize(),
                            )
                            if (canvasScale != 1f || canvasPan != Offset.Zero) {
                                Surface(
                                    modifier = Modifier
                                        .align(Alignment.BottomEnd)
                                        .padding(8.dp)
                                        .clip(RoundedCornerShape(999.dp))
                                        .clickable {
                                            canvasScale = 1f
                                            canvasPan = Offset.Zero
                                        },
                                    color = MaterialTheme.colorScheme.surface.copy(alpha = 0.88f),
                                    border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
                                ) {
                                    Row(
                                        modifier = Modifier.padding(horizontal = 8.dp, vertical = 4.dp),
                                        verticalAlignment = Alignment.CenterVertically,
                                        horizontalArrangement = Arrangement.spacedBy(4.dp),
                                    ) {
                                        Icon(Icons.Outlined.Refresh, contentDescription = null, modifier = Modifier.size(14.dp))
                                        Text(
                                            text = stringResource(R.string.blueprint_editor_reset_view),
                                            style = MaterialTheme.typography.labelSmall,
                                        )
                                    }
                                }
                            }
                        }
                    }

                    val controlsPane: @Composable (Modifier) -> Unit = { paneMod ->
                        Column(
                            modifier = paneMod,
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                            ) {
                                MaaButton(
                                    enabled = summaryItems.isNotEmpty(),
                                    onClick = {
                                        val target = summaryItems.firstOrNull { it.materialId in highlightedMaterialIds }
                                            ?: summaryItems.firstOrNull()
                                        replaceSourceItem = target
                                    },
                                    modifier = Modifier.weight(1f),
                                ) {
                                    Icon(Icons.Outlined.SwapHoriz, contentDescription = null, modifier = Modifier.size(15.dp))
                                    Spacer(modifier = Modifier.width(4.dp))
                                    Text(
                                        text = stringResource(R.string.blueprint_editor_one_click_replace),
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                                MaaOutlinedButton(
                                    enabled = summaryItems.isNotEmpty(),
                                    onClick = { showGroupSelector = true },
                                    modifier = Modifier.weight(1f),
                                ) {
                                    Text(
                                        text = stringResource(R.string.blueprint_editor_group_replace),
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                            }
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                            ) {
                                MaaOutlinedButton(
                                    enabled = summaryItems.isNotEmpty(),
                                    onClick = { showUnlockedAutoMap = true },
                                    modifier = Modifier.weight(1f),
                                ) {
                                    Icon(Icons.Outlined.AutoAwesome, contentDescription = null, modifier = Modifier.size(15.dp))
                                    Spacer(modifier = Modifier.width(4.dp))
                                    Text(
                                        text = stringResource(R.string.blueprint_editor_auto_map_unlocked),
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                                MaaOutlinedButton(
                                    enabled = summaryItems.isNotEmpty(),
                                    onClick = { showMapLocationPicker = true },
                                    modifier = Modifier.weight(1f),
                                ) {
                                    Icon(Icons.Outlined.LocationOn, contentDescription = null, modifier = Modifier.size(15.dp))
                                    Spacer(modifier = Modifier.width(4.dp))
                                    Text(
                                        text = stringResource(
                                            R.string.blueprint_location_chip_short,
                                            bounds.minGx,
                                            bounds.maxGz,
                                        ),
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                            }

                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                horizontalArrangement = Arrangement.spacedBy(6.dp),
                            ) {
                                MaaOutlinedButton(
                                    enabled = summaryItems.isNotEmpty() && !exporting,
                                    onClick = {
                                        val slug = sanitizeBlueprintSlug(meta.name)
                                        try {
                                            editorExportPngLauncher.launch("${slug}_plan.png")
                                        } catch (_: ActivityNotFoundException) {
                                            val doc = history?.current ?: return@MaaOutlinedButton
                                            exporting = true
                                            scope.launch {
                                                try {
                                                    val artifact = withContext(MaaDispatchers.Default) {
                                                        TileArtExporter.exportPlanPng(
                                                            document = doc,
                                                            options = TileArtPngOptions(
                                                                mode = TileArtRenderMode.CONSTRUCTION_PLAN,
                                                                daylightPreview = daylightPreview,
                                                                highlightedMaterialIds = highlightedMaterialIds,
                                                                title = meta.name,
                                                            ),
                                                            catalog = catalog,
                                                            stamps = stamps,
                                                        )
                                                    }
                                                    shareTileArtFile(
                                                        context = context,
                                                        fileName = "${slug}_plan.png",
                                                        mimeType = "image/png",
                                                        chooserTitle = context.getString(R.string.tileart_exp_share_chooser),
                                                        bytes = artifact.pngBytes,
                                                    )
                                                } catch (e: CancellationException) {
                                                    throw e
                                                } catch (e: Exception) {
                                                    banner = EditorBanner(
                                                        message = context.getString(
                                                            R.string.tileart_exp_export_failed,
                                                            e.message ?: e.javaClass.simpleName,
                                                        ),
                                                        isError = true,
                                                    )
                                                } finally {
                                                    exporting = false
                                                }
                                            }
                                        }
                                    },
                                    modifier = Modifier.weight(1f),
                                ) {
                                    Icon(Icons.Outlined.FileDownload, contentDescription = null, modifier = Modifier.size(15.dp))
                                    Spacer(modifier = Modifier.width(4.dp))
                                    Text(
                                        text = stringResource(R.string.tileart_exp_export_png),
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                                MaaOutlinedButton(
                                    enabled = summaryItems.isNotEmpty() && !exporting,
                                    onClick = {
                                        val slug = sanitizeBlueprintSlug(meta.name)
                                        try {
                                            editorExportCsvLauncher.launch("${slug}.csv")
                                        } catch (_: ActivityNotFoundException) {
                                            val doc = history?.current ?: return@MaaOutlinedButton
                                            exporting = true
                                            scope.launch {
                                                try {
                                                    val csvText = withContext(MaaDispatchers.Default) {
                                                        TileArtExporter.exportCsv(
                                                            document = doc,
                                                            format = TileArtCsvFormat.ROW_LIST,
                                                            catalog = catalog,
                                                            stamps = stamps,
                                                            labels = buildLocalizedCsvLabels(context),
                                                        )
                                                    }
                                                    shareTileArtFile(
                                                        context = context,
                                                        fileName = "${slug}.csv",
                                                        mimeType = "text/csv",
                                                        chooserTitle = context.getString(R.string.tileart_exp_share_csv_chooser),
                                                        bytes = csvText.toByteArray(Charsets.UTF_8),
                                                    )
                                                } catch (e: CancellationException) {
                                                    throw e
                                                } catch (e: Exception) {
                                                    banner = EditorBanner(
                                                        message = context.getString(
                                                            R.string.tileart_exp_export_failed,
                                                            e.message ?: e.javaClass.simpleName,
                                                        ),
                                                        isError = true,
                                                    )
                                                } finally {
                                                    exporting = false
                                                }
                                            }
                                        }
                                    },
                                    modifier = Modifier.weight(1f),
                                ) {
                                    Icon(Icons.Outlined.FileDownload, contentDescription = null, modifier = Modifier.size(15.dp))
                                    Spacer(modifier = Modifier.width(4.dp))
                                    Text(
                                        text = stringResource(R.string.tileart_exp_export_csv),
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                            }

                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.SpaceBetween,
                            ) {
                                Text(
                                    text = if (highlightedMaterialIds.isEmpty()) {
                                        stringResource(R.string.blueprint_editor_materials_header, summaryItems.size)
                                    } else {
                                        stringResource(
                                            R.string.tileart_exp_highlight_header_fmt,
                                            highlightedMaterialIds.size,
                                            summaryItems.size,
                                        )
                                    },
                                    style = MaterialTheme.typography.labelMedium,
                                    fontWeight = FontWeight.SemiBold,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                    modifier = Modifier.weight(1f),
                                )
                                if (highlightedMaterialIds.isNotEmpty()) {
                                    TextButton(onClick = { highlightedMaterialIds = emptySet() }) {
                                        Text(
                                            text = stringResource(R.string.tileart_exp_highlight_clear),
                                            style = MaterialTheme.typography.labelSmall,
                                        )
                                    }
                                }
                            }

                            if (summaryItems.isEmpty()) {
                                Text(
                                    text = stringResource(R.string.blueprint_editor_materials_empty),
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                    modifier = Modifier
                                        .weight(1f)
                                        .padding(vertical = 8.dp),
                                )
                            } else {
                                LazyColumn(
                                    modifier = Modifier
                                        .weight(1f)
                                        .fillMaxWidth(),
                                    verticalArrangement = Arrangement.spacedBy(6.dp),
                                ) {
                                    items(summaryItems, key = { it.materialId }) { item ->
                                        val isSelected = item.materialId in highlightedMaterialIds
                                        Surface(
                                            modifier = Modifier
                                                .fillMaxWidth()
                                                .clip(RoundedCornerShape(10.dp))
                                                .clickable {
                                                    highlightedMaterialIds = if (isSelected) {
                                                        highlightedMaterialIds - item.materialId
                                                    } else {
                                                        highlightedMaterialIds + item.materialId
                                                    }
                                                },
                                            color = if (isSelected) {
                                                MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.55f)
                                            } else {
                                                MaterialTheme.colorScheme.surfaceContainerLow
                                            },
                                            border = BorderStroke(
                                                width = if (isSelected) 1.5.dp else MaaDesignTokens.Separator.thickness,
                                                color = if (isSelected) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.outlineVariant,
                                            ),
                                        ) {
                                            Row(
                                                modifier = Modifier
                                                    .fillMaxWidth()
                                                    .padding(horizontal = 10.dp, vertical = 6.dp),
                                                verticalAlignment = Alignment.CenterVertically,
                                                horizontalArrangement = Arrangement.spacedBy(8.dp),
                                            ) {
                                                MaterialSwatchBox(
                                                    primaryArgb = if (daylightPreview) item.previewArgb else item.matchArgb,
                                                    secondaryArgb = item.matchArgb,
                                                    sizeDp = 22,
                                                )
                                                Column(modifier = Modifier.weight(1f)) {
                                                    Text(
                                                        text = item.localizedName(),
                                                        style = MaterialTheme.typography.bodyMedium,
                                                        fontWeight = FontWeight.Medium,
                                                        maxLines = 1,
                                                        overflow = TextOverflow.Ellipsis,
                                                    )
                                                    Text(
                                                        text = stringResource(
                                                            R.string.blueprint_editor_item_meta,
                                                            item.cellCount,
                                                            item.brush3x3Count,
                                                            item.brush1x1Count,
                                                        ),
                                                        style = MaterialTheme.typography.labelSmall,
                                                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                                                    )
                                                }
                                                TextButton(
                                                    onClick = { replaceSourceItem = item },
                                                ) {
                                                    Icon(
                                                        imageVector = Icons.Outlined.SwapHoriz,
                                                        contentDescription = null,
                                                        modifier = Modifier.size(15.dp),
                                                    )
                                                    Spacer(modifier = Modifier.width(4.dp))
                                                    Text(stringResource(R.string.blueprint_editor_item_replace))
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }

                    BoxWithConstraints(
                        modifier = Modifier
                            .weight(1f)
                            .fillMaxWidth(),
                    ) {
                        val isWideLandscape = maxWidth >= 560.dp && maxWidth > maxHeight
                        if (isWideLandscape) {
                            Row(
                                modifier = Modifier.fillMaxSize(),
                                horizontalArrangement = Arrangement.spacedBy(10.dp),
                            ) {
                                canvasPane(
                                    Modifier
                                        .weight(0.52f)
                                        .fillMaxHeight(),
                                )
                                controlsPane(
                                    Modifier
                                        .weight(0.48f)
                                        .fillMaxHeight(),
                                )
                            }
                        } else {
                            val portraitCanvasHeight = (maxHeight * 0.40f).coerceIn(160.dp, 220.dp)
                            Column(
                                modifier = Modifier.fillMaxSize(),
                                verticalArrangement = Arrangement.spacedBy(8.dp),
                            ) {
                                canvasPane(
                                    Modifier
                                        .fillMaxWidth()
                                        .height(portraitCanvasHeight),
                                )
                                controlsPane(
                                    Modifier
                                        .weight(1f)
                                        .fillMaxWidth(),
                                )
                            }
                        }
                    }
                }
            }
        }
    }

    // 1. 单材质一键替换弹窗
    replaceSourceItem?.let { src ->
        BlueprintMaterialPickerDialog(
            title = stringResource(R.string.blueprint_picker_title_replace, src.localizedName()),
            materials = catalog,
            daylightPreview = daylightPreview,
            selectedMaterialId = src.materialId,
            allowClear = true,
            onSelect = { destId ->
                replaceSourceItem = null
                val doc = history?.current ?: return@BlueprintMaterialPickerDialog
                val outcome = BlueprintMaterialReplacer.replaceMaterial(
                    document = doc,
                    fromMaterialId = src.materialId,
                    toMaterialId = destId,
                    respectProtected = true,
                    recompile3x3 = true,
                    catalog = catalog,
                )
                if (src.materialId in highlightedMaterialIds) {
                    highlightedMaterialIds = if (destId != null) {
                        (highlightedMaterialIds - src.materialId) + destId
                    } else {
                        highlightedMaterialIds - src.materialId
                    }
                }
                applyOutcome(outcome, showNotice = true)
            },
            onDismiss = { replaceSourceItem = null },
        )
    }

    // 2. 画笔材质选择弹窗
    if (showBrushPicker) {
        BlueprintMaterialPickerDialog(
            title = stringResource(R.string.blueprint_picker_title_brush),
            materials = catalog,
            daylightPreview = daylightPreview,
            selectedMaterialId = brushMaterialId,
            allowClear = false,
            onSelect = { chosen ->
                showBrushPicker = false
                if (chosen != null) brushMaterialId = chosen
            },
            onDismiss = { showBrushPicker = false },
        )
    }

    // 3. 按颜色组一键批量替换：先选组，再选目标材质
    if (showGroupSelector) {
        val usedGroups = remember(summaryItems) {
            summaryItems.groupBy { it.colorGroup }
                .entries
                .sortedByDescending { entry -> entry.value.sumOf { it.cellCount } }
        }
        AlertDialog(
            onDismissRequest = { showGroupSelector = false },
            title = { Text(stringResource(R.string.blueprint_group_dialog_title)) },
            text = {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    for ((group, list) in usedGroups) {
                        val totalCells = list.sumOf { it.cellCount }
                        MaaChoiceChip(
                            label = "${colorGroupLabel(group)} ($totalCells)",
                            selected = false,
                            onClick = {
                                showGroupSelector = false
                                replaceGroupTarget = group
                            },
                            leading = {
                                val firstColor = list.firstOrNull()?.let {
                                    if (daylightPreview) it.previewArgb else it.matchArgb
                                } ?: 0xFF9E9E9E.toInt()
                                Box(
                                    modifier = Modifier
                                        .size(10.dp)
                                        .clip(CircleShape)
                                        .background(Color(firstColor)),
                                )
                            },
                        )
                    }
                }
            },
            confirmButton = {},
            dismissButton = {
                TextButton(onClick = { showGroupSelector = false }) {
                    Text(stringResource(R.string.dialog_cancel))
                }
            },
        )
    }

    replaceGroupTarget?.let { group ->
        BlueprintMaterialPickerDialog(
            title = stringResource(R.string.blueprint_picker_title_group, colorGroupLabel(group)),
            materials = catalog,
            daylightPreview = daylightPreview,
            selectedMaterialId = null,
            allowClear = true,
            onSelect = { destId ->
                replaceGroupTarget = null
                val doc = history?.current ?: return@BlueprintMaterialPickerDialog
                val outcome = BlueprintMaterialReplacer.replaceColorGroup(
                    document = doc,
                    fromColorGroup = group,
                    toMaterialId = destId,
                    respectProtected = true,
                    recompile3x3 = true,
                    catalog = catalog,
                )
                applyOutcome(outcome, showNotice = true)
            },
            onDismiss = { replaceGroupTarget = null },
        )
    }

    // 4. 未解锁材质一键自动映射弹窗
    if (showUnlockedAutoMap) {
        val usedIds = remember(summaryItems) { summaryItems.map { it.materialId }.toSet() }
        BlueprintUnlockedMaterialsDialog(
            materials = catalog,
            initialSelected = usedIds.ifEmpty { catalog.map { it.id }.toSet() },
            usedIds = usedIds,
            daylightPreview = daylightPreview,
            confirmLabel = { count -> stringResource(R.string.blueprint_unlocked_apply, count) },
            onConfirm = { unlockedIds ->
                showUnlockedAutoMap = false
                val doc = history?.current ?: return@BlueprintUnlockedMaterialsDialog
                if (unlockedIds.isNotEmpty()) {
                    val outcome = BlueprintMaterialReplacer.replaceUnsupportedMaterials(
                        document = doc,
                        unlockedMaterialIds = unlockedIds,
                        metric = PaletteDistanceMetric.CIELAB_DE2000,
                        respectProtected = true,
                        recompile3x3 = true,
                        catalog = catalog,
                    )
                    applyOutcome(outcome, showNotice = true)
                }
            },
            onDismiss = { showUnlockedAutoMap = false },
        )
    }

    // 5. 岛屿地图点击选址 / 指定建造坐标弹窗
    val activeBounds = bounds
    if (showMapLocationPicker && activeBounds != null) {
        val piRoot = remember(packStore) { packStore.blueprintsRootOrNull()?.parentFile?.parentFile }
        BlueprintMapLocationPickerDialog(
            piRoot = piRoot,
            initialAnchorGx = activeBounds.minGx,
            initialAnchorGz = activeBounds.maxGz,
            blueprintWidth = activeBounds.gridWidth,
            blueprintHeight = activeBounds.gridHeight,
            onConfirm = { newGx, newGz ->
                showMapLocationPicker = false
                val h = history ?: return@BlueprintMapLocationPickerDialog
                val moved = BlueprintMaterialReplacer.reanchorDocument(
                    document = h.current,
                    targetGx = newGx,
                    targetGz = newGz,
                    anchorByCenter = false,
                )
                if (moved != h.current) {
                    h.push(moved)
                    docVersion++
                    dirty = true
                    banner = EditorBanner(
                        message = context.getString(R.string.blueprint_location_moved_banner, newGx, newGz),
                        isError = false,
                    )
                }
            },
            onDismiss = { showMapLocationPicker = false },
        )
    }
}

/**
 * 本地图片 → 29 路砖颜色与材质匹配向导弹窗（支持 1×1 至 160×160 自由宽高 + 锁比计算、多选材质同步高亮预览、
 * 施工图 PNG / CSV 导出与分享、ΔE2000 / tileArt RGB、3 种印花模式、孤点降噪与已解锁材质筛选）。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun BlueprintImageImportDialog(
    packStore: BlueprintPackStore,
    onDismiss: () -> Unit,
    onImported: (BlueprintPackMeta) -> Unit,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()

    var catalog by remember { mutableStateOf(BlueprintMaterialCatalog.builtInMaterials) }
    var stamps by remember { mutableStateOf(BlueprintMaterialCatalog.builtInStamps) }
    LaunchedEffect(packStore) {
        val catDoc = withContext(MaaDispatchers.IO) {
            val piRoot = packStore.blueprintsRootOrNull()?.parentFile?.parentFile
            BlueprintMaterialCatalog.loadFromPiRootOrDefault(piRoot)
        }
        catalog = catDoc.materials.ifEmpty { BlueprintMaterialCatalog.builtInMaterials }
        stamps = catDoc.stamps.ifEmpty { BlueprintMaterialCatalog.builtInStamps }
    }

    var imageBuffer by remember { mutableStateOf<DecodedImageBuffer?>(null) }
    var blueprintName by remember { mutableStateOf("road_art") }
    var widthText by remember { mutableStateOf(BlueprintPaletteMatcher.DEFAULT_CANVAS_SIDE.toString()) }
    var heightText by remember { mutableStateOf(BlueprintPaletteMatcher.DEFAULT_CANVAS_SIDE.toString()) }
    var lockAspectRatio by remember { mutableStateOf(true) }
    var clampedRawHint by remember { mutableStateOf<Int?>(null) }
    var anchorGxText by remember { mutableStateOf("400") }
    var anchorGzText by remember { mutableStateOf("200") }
    var metric by remember { mutableStateOf(PaletteDistanceMetric.CIELAB_DE2000) }
    var matchMode by remember { mutableStateOf(PaletteMatchMode.TILE_ONLY) }
    var despeckle by remember { mutableStateOf(true) }
    var allowedMaterialIds by remember { mutableStateOf<Set<String>>(emptySet()) }
    var showMaterialFilter by remember { mutableStateOf(false) }

    var previewDaylight by remember { mutableStateOf(true) }
    var highlightedMaterialIds by remember { mutableStateOf<Set<String>>(emptySet()) }
    var previewScale by remember { mutableFloatStateOf(1f) }
    var previewPan by remember { mutableStateOf(Offset.Zero) }

    var matching by remember { mutableStateOf(false) }
    var saving by remember { mutableStateOf(false) }
    var exporting by remember { mutableStateOf(false) }
    var matchResult by remember { mutableStateOf<PaletteMatchResult?>(null) }
    var errorMessage by remember { mutableStateOf<String?>(null) }
    var exportNotice by remember { mutableStateOf<EditorBanner?>(null) }

    val parsedWidth = widthText.trim().toIntOrNull()?.coerceIn(
        BlueprintPaletteMatcher.MIN_CANVAS_SIDE,
        BlueprintPaletteMatcher.MAX_CANVAS_SIDE,
    )
    val parsedHeight = heightText.trim().toIntOrNull()?.coerceIn(
        BlueprintPaletteMatcher.MIN_CANVAS_SIDE,
        BlueprintPaletteMatcher.MAX_CANVAS_SIDE,
    )

    fun applyWidthEdit(raw: String) {
        val cleaned = raw.filter(Char::isDigit).take(3)
        widthText = cleaned
        val w = cleaned.toIntOrNull()
        val buf = imageBuffer
        if (lockAspectRatio && buf != null && w != null && w > 0) {
            val locked = BlueprintPaletteMatcher.computeLockedDimensions(
                srcWidth = buf.width,
                srcHeight = buf.height,
                editedValue = w,
                editedAxis = LockedDimensionAxis.WIDTH,
            )
            heightText = locked.height.toString()
            clampedRawHint = if (locked.clamped) locked.rawComputed else null
        } else {
            clampedRawHint = null
        }
    }

    fun applyHeightEdit(raw: String) {
        val cleaned = raw.filter(Char::isDigit).take(3)
        heightText = cleaned
        val h = cleaned.toIntOrNull()
        val buf = imageBuffer
        if (lockAspectRatio && buf != null && h != null && h > 0) {
            val locked = BlueprintPaletteMatcher.computeLockedDimensions(
                srcWidth = buf.width,
                srcHeight = buf.height,
                editedValue = h,
                editedAxis = LockedDimensionAxis.HEIGHT,
            )
            widthText = locked.width.toString()
            clampedRawHint = if (locked.clamped) locked.rawComputed else null
        } else {
            clampedRawHint = null
        }
    }

    fun applyPresetSize(presetSize: Int) {
        val buf = imageBuffer
        if (lockAspectRatio && buf != null) {
            val locked = BlueprintPaletteMatcher.computeLockedDimensionsForPreset(
                srcWidth = buf.width,
                srcHeight = buf.height,
                presetMaxEdge = presetSize,
            )
            widthText = locked.width.toString()
            heightText = locked.height.toString()
            clampedRawHint = if (locked.clamped) locked.rawComputed else null
        } else {
            widthText = presetSize.toString()
            heightText = presetSize.toString()
            clampedRawHint = null
        }
    }

    val imagePicker = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.GetContent(),
    ) { uri ->
        if (uri == null) return@rememberLauncherForActivityResult
        errorMessage = null
        exportNotice = null
        matching = true
        scope.launch {
            val decoded = withContext(MaaDispatchers.IO) {
                decodeUriToArgbBuffer(context, uri, maxEdgePx = 512)
            }
            if (decoded == null) {
                matching = false
                errorMessage = context.getString(R.string.blueprint_img_decode_failed)
            } else {
                imageBuffer = decoded
                highlightedMaterialIds = emptySet()
                previewScale = 1f
                previewPan = Offset.Zero
                val stem = decoded.fileName.substringBeforeLast('.').trim()
                if (stem.isNotEmpty()) {
                    blueprintName = stem.take(36)
                }
                if (lockAspectRatio) {
                    val curMax = max(parsedWidth ?: 20, parsedHeight ?: 20)
                        .coerceIn(BlueprintPaletteMatcher.MIN_CANVAS_SIDE, BlueprintPaletteMatcher.MAX_CANVAS_SIDE)
                    val locked = BlueprintPaletteMatcher.computeLockedDimensionsForPreset(
                        srcWidth = decoded.width,
                        srcHeight = decoded.height,
                        presetMaxEdge = curMax,
                    )
                    widthText = locked.width.toString()
                    heightText = locked.height.toString()
                    clampedRawHint = if (locked.clamped) locked.rawComputed else null
                }
            }
        }
    }

    val exportPngLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.CreateDocument("image/png"),
    ) { uri ->
        val res = matchResult ?: return@rememberLauncherForActivityResult
        if (uri == null) return@rememberLauncherForActivityResult
        exporting = true
        exportNotice = null
        val snapHighlights = highlightedMaterialIds
        val snapDaylight = previewDaylight
        val snapTitle = blueprintName
        val snapCatalog = catalog
        val snapStamps = stamps
        scope.launch {
            try {
                val artifact = withContext(MaaDispatchers.Default) {
                    TileArtExporter.exportPlanPng(
                        result = res,
                        options = TileArtPngOptions(
                            mode = TileArtRenderMode.CONSTRUCTION_PLAN,
                            daylightPreview = snapDaylight,
                            highlightedMaterialIds = snapHighlights,
                            title = snapTitle,
                        ),
                        catalog = snapCatalog,
                        stamps = snapStamps,
                    )
                }
                withContext(MaaDispatchers.IO) {
                    writeBytesToUri(context, uri, artifact.pngBytes)
                }
                exportNotice = EditorBanner(
                    message = context.getString(R.string.tileart_exp_export_png_saved, artifact.widthPx, artifact.heightPx),
                    isError = false,
                )
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                exportNotice = EditorBanner(
                    message = context.getString(R.string.tileart_exp_export_failed, e.message ?: e.javaClass.simpleName),
                    isError = true,
                )
            } finally {
                exporting = false
            }
        }
    }

    val exportCsvLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.CreateDocument("text/csv"),
    ) { uri ->
        val res = matchResult ?: return@rememberLauncherForActivityResult
        if (uri == null) return@rememberLauncherForActivityResult
        exporting = true
        exportNotice = null
        val snapCatalog = catalog
        val snapStamps = stamps
        val csvLabels = buildLocalizedCsvLabels(context)
        scope.launch {
            try {
                val csvText = withContext(MaaDispatchers.Default) {
                    TileArtExporter.exportCsv(
                        result = res,
                        format = TileArtCsvFormat.ROW_LIST,
                        catalog = snapCatalog,
                        stamps = snapStamps,
                        labels = csvLabels,
                    )
                }
                withContext(MaaDispatchers.IO) {
                    writeBytesToUri(context, uri, csvText.toByteArray(Charsets.UTF_8))
                }
                val filledCount = res.materialCounts.values.sum()
                exportNotice = EditorBanner(
                    message = context.getString(R.string.tileart_exp_export_csv_saved, filledCount),
                    isError = false,
                )
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                exportNotice = EditorBanner(
                    message = context.getString(R.string.tileart_exp_export_failed, e.message ?: e.javaClass.simpleName),
                    isError = true,
                )
            } finally {
                exporting = false
            }
        }
    }

    fun sharePlanPngNow(res: PaletteMatchResult) {
        if (exporting) return
        exporting = true
        exportNotice = null
        val slug = sanitizeBlueprintSlug(blueprintName)
        val snapHighlights = highlightedMaterialIds
        val snapDaylight = previewDaylight
        val snapTitle = blueprintName
        val snapCatalog = catalog
        val snapStamps = stamps
        scope.launch {
            try {
                val artifact = withContext(MaaDispatchers.Default) {
                    TileArtExporter.exportPlanPng(
                        result = res,
                        options = TileArtPngOptions(
                            mode = TileArtRenderMode.CONSTRUCTION_PLAN,
                            daylightPreview = snapDaylight,
                            highlightedMaterialIds = snapHighlights,
                            title = snapTitle,
                        ),
                        catalog = snapCatalog,
                        stamps = snapStamps,
                    )
                }
                shareTileArtFile(
                    context = context,
                    fileName = "${slug}_plan.png",
                    mimeType = "image/png",
                    chooserTitle = context.getString(R.string.tileart_exp_share_chooser),
                    bytes = artifact.pngBytes,
                )
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                exportNotice = EditorBanner(
                    message = context.getString(R.string.tileart_exp_export_failed, e.message ?: e.javaClass.simpleName),
                    isError = true,
                )
            } finally {
                exporting = false
            }
        }
    }

    fun shareCsvNow(res: PaletteMatchResult) {
        if (exporting) return
        exporting = true
        exportNotice = null
        val slug = sanitizeBlueprintSlug(blueprintName)
        val snapCatalog = catalog
        val snapStamps = stamps
        val csvLabels = buildLocalizedCsvLabels(context)
        scope.launch {
            try {
                val csvText = withContext(MaaDispatchers.Default) {
                    TileArtExporter.exportCsv(
                        result = res,
                        format = TileArtCsvFormat.ROW_LIST,
                        catalog = snapCatalog,
                        stamps = snapStamps,
                        labels = csvLabels,
                    )
                }
                shareTileArtFile(
                    context = context,
                    fileName = "${slug}.csv",
                    mimeType = "text/csv",
                    chooserTitle = context.getString(R.string.tileart_exp_share_csv_chooser),
                    bytes = csvText.toByteArray(Charsets.UTF_8),
                )
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                exportNotice = EditorBanner(
                    message = context.getString(R.string.tileart_exp_export_failed, e.message ?: e.javaClass.simpleName),
                    isError = true,
                )
            } finally {
                exporting = false
            }
        }
    }

    LaunchedEffect(
        imageBuffer,
        parsedWidth,
        parsedHeight,
        anchorGxText,
        anchorGzText,
        metric,
        matchMode,
        despeckle,
        allowedMaterialIds,
        catalog,
    ) {
        val buf = imageBuffer ?: return@LaunchedEffect
        val tw = parsedWidth ?: return@LaunchedEffect
        val th = parsedHeight ?: return@LaunchedEffect
        matching = true
        errorMessage = null
        if (tw * th >= 1600) {
            delay(160)
        }
        val gx = anchorGxText.trim().toIntOrNull() ?: 400
        val gz = anchorGzText.trim().toIntOrNull() ?: 200
        val computed = try {
            withContext(MaaDispatchers.Default) {
                BlueprintPaletteMatcher.matchArgbImage(
                    srcWidth = buf.width,
                    srcHeight = buf.height,
                    argbPixels = buf.argbPixels,
                    config = PaletteMatchConfig(
                        targetWidth = tw,
                        targetHeight = th,
                        anchorGx = gx,
                        anchorGz = gz,
                        mode = matchMode,
                        metric = metric,
                        allowedMaterialIds = allowedMaterialIds,
                        despeckleIsolated = despeckle,
                        pack3x3 = true,
                    ),
                    blueprintId = sanitizeBlueprintSlug(blueprintName),
                    islandType = "default_island",
                    catalog = catalog,
                )
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            matching = false
            matchResult = null
            errorMessage = e.message ?: e.javaClass.simpleName
            return@LaunchedEffect
        }
        matching = false
        matchResult = computed
        if (highlightedMaterialIds.isNotEmpty()) {
            val validKeys = computed.materialCounts.keys
            highlightedMaterialIds = highlightedMaterialIds.intersect(validKeys)
        }
    }

    val materialById = remember(catalog) { catalog.associateBy { it.id } }
    val stampById = remember(stamps) { stamps.associateBy { it.id } }
    val previewBounds = remember(matchResult) { matchResult?.let { extractCanvasBounds(it.document) } }
    val sortedMatchMaterials = remember(matchResult) {
        matchResult?.materialCounts
            ?.entries
            ?.filter { it.value > 0 }
            ?.sortedWith(compareByDescending<Map.Entry<String, Int>> { it.value }.thenBy { it.key })
            .orEmpty()
    }

    MaaModalSheet(onDismiss = onDismiss) { sheetModifier ->
        Column(
            modifier = sheetModifier
                .verticalScroll(rememberScrollState()),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaSheetHeader(
                title = stringResource(R.string.blueprint_img_title),
                onClose = onDismiss,
            )

            MaaOutlinedButton(
                onClick = {
                    try {
                        imagePicker.launch("image/*")
                    } catch (_: ActivityNotFoundException) {
                        errorMessage = context.getString(R.string.blueprint_mgr_picker_unavailable)
                    }
                },
                modifier = Modifier.fillMaxWidth(),
            ) {
                Icon(Icons.Outlined.Image, contentDescription = null, modifier = Modifier.size(18.dp))
                Spacer(modifier = Modifier.width(6.dp))
                Text(
                    text = stringResource(
                        if (imageBuffer == null) R.string.blueprint_img_pick_action
                        else R.string.blueprint_img_repick_action,
                    ),
                )
            }

            errorMessage?.let { msg ->
                Surface(
                    modifier = Modifier.fillMaxWidth(),
                    shape = RoundedCornerShape(8.dp),
                    color = MaterialTheme.colorScheme.errorContainer,
                ) {
                    Text(
                        text = msg,
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onErrorContainer,
                        modifier = Modifier.padding(10.dp),
                    )
                }
            }

            exportNotice?.let { notice ->
                Surface(
                    modifier = Modifier.fillMaxWidth(),
                    shape = RoundedCornerShape(8.dp),
                    color = if (notice.isError) {
                        MaterialTheme.colorScheme.errorContainer
                    } else {
                        MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.65f)
                    },
                ) {
                    Text(
                        text = notice.message,
                        style = MaterialTheme.typography.bodySmall,
                        color = if (notice.isError) {
                            MaterialTheme.colorScheme.onErrorContainer
                        } else {
                            MaterialTheme.colorScheme.onPrimaryContainer
                        },
                        modifier = Modifier.padding(10.dp),
                    )
                }
            }

            if (matching || exporting) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(vertical = 8.dp),
                    horizontalArrangement = Arrangement.Center,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    CircularProgressIndicator(modifier = Modifier.size(18.dp), strokeWidth = 2.dp)
                    Spacer(modifier = Modifier.width(8.dp))
                    Text(
                        text = stringResource(
                            if (exporting) R.string.tileart_exp_exporting else R.string.blueprint_img_matching,
                        ),
                        style = MaterialTheme.typography.bodySmall,
                    )
                }
            }

            if (!matching && previewBounds != null && matchResult != null) {
                val res = matchResult!!
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(220.dp)
                        .clip(RoundedCornerShape(MaaTheme.style.radii.card))
                        .border(
                            width = MaaDesignTokens.Separator.thickness,
                            color = MaterialTheme.colorScheme.outline,
                            shape = RoundedCornerShape(MaaTheme.style.radii.card),
                        ),
                ) {
                    BlueprintRoadCanvas(
                        bounds = previewBounds,
                        materialById = materialById,
                        stampById = stampById,
                        daylightPreview = previewDaylight,
                        highlightedMaterialIds = highlightedMaterialIds,
                        interactiveTool = BlueprintCanvasTool.PAN_ZOOM,
                        scale = previewScale,
                        pan = previewPan,
                        onTransform = { zoomDelta, panDelta ->
                            previewScale = (previewScale * zoomDelta).coerceIn(0.6f, 8f)
                            previewPan = Offset(previewPan.x + panDelta.x, previewPan.y + panDelta.y)
                        },
                        onPaintCell = {},
                        modifier = Modifier.fillMaxSize(),
                    )
                    Row(
                        modifier = Modifier
                            .align(Alignment.BottomEnd)
                            .padding(6.dp),
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        Surface(
                            modifier = Modifier
                                .clip(RoundedCornerShape(999.dp))
                                .clickable { previewDaylight = !previewDaylight },
                            color = MaterialTheme.colorScheme.surface.copy(alpha = 0.90f),
                            border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
                        ) {
                            Text(
                                text = stringResource(
                                    if (previewDaylight) R.string.blueprint_editor_preview_daylight
                                    else R.string.blueprint_editor_preview_match,
                                ),
                                style = MaterialTheme.typography.labelSmall,
                                modifier = Modifier.padding(horizontal = 8.dp, vertical = 4.dp),
                            )
                        }
                        if (previewScale != 1f || previewPan != Offset.Zero) {
                            Surface(
                                modifier = Modifier
                                    .clip(RoundedCornerShape(999.dp))
                                    .clickable {
                                        previewScale = 1f
                                        previewPan = Offset.Zero
                                    },
                                color = MaterialTheme.colorScheme.surface.copy(alpha = 0.90f),
                                border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
                            ) {
                                Text(
                                    text = stringResource(R.string.blueprint_editor_reset_view),
                                    style = MaterialTheme.typography.labelSmall,
                                    modifier = Modifier.padding(horizontal = 8.dp, vertical = 4.dp),
                                )
                            }
                        }
                    }
                }
                Text(
                    text = stringResource(
                        R.string.blueprint_img_preview_stats,
                        res.width,
                        res.height,
                        res.materialCounts.size,
                        res.materialCounts.values.sum(),
                        res.packed3x3Count,
                        res.packed1x1Count,
                        res.stampCount,
                    ),
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )

                // 多选材质同步高亮芯片条
                if (sortedMatchMaterials.isNotEmpty()) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.SpaceBetween,
                    ) {
                        Text(
                            text = stringResource(
                                R.string.tileart_exp_highlight_header_fmt,
                                highlightedMaterialIds.size,
                                sortedMatchMaterials.size,
                            ),
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = FontWeight.SemiBold,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                            modifier = Modifier.weight(1f),
                        )
                        if (highlightedMaterialIds.isNotEmpty()) {
                            TextButton(onClick = { highlightedMaterialIds = emptySet() }) {
                                Icon(Icons.Outlined.Clear, contentDescription = null, modifier = Modifier.size(14.dp))
                                Spacer(modifier = Modifier.width(2.dp))
                                Text(
                                    text = stringResource(R.string.tileart_exp_highlight_clear),
                                    style = MaterialTheme.typography.labelSmall,
                                )
                            }
                        }
                    }
                    Text(
                        text = stringResource(R.string.tileart_exp_highlight_hint),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        for ((matId, count) in sortedMatchMaterials) {
                            val spec = materialById[matId]
                            val selected = matId in highlightedMaterialIds
                            val chipLabel = if (spec != null) {
                                "${spec.csvCode} ${spec.localizedName()} ×$count"
                            } else {
                                "$matId ×$count"
                            }
                            MaaChoiceChip(
                                label = chipLabel,
                                selected = selected,
                                onClick = {
                                    highlightedMaterialIds = if (selected) {
                                        highlightedMaterialIds - matId
                                    } else {
                                        highlightedMaterialIds + matId
                                    }
                                },
                                leading = {
                                    val argb = when {
                                        spec == null -> 0xFF9E9E9E.toInt()
                                        previewDaylight -> spec.previewArgb()
                                        else -> spec.matchArgb()
                                    }
                                    Box(
                                        modifier = Modifier
                                            .size(10.dp)
                                            .clip(CircleShape)
                                            .background(Color(argb)),
                                    )
                                },
                            )
                        }
                    }
                }

                // 导出施工图 PNG / 导出 CSV（SAF 优先，精简 ROM 自动回退分享）+ 快捷分享按钮
                FlowRow(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    MaaOutlinedButton(
                        enabled = !exporting,
                        onClick = {
                            val slug = sanitizeBlueprintSlug(blueprintName)
                            try {
                                exportPngLauncher.launch("${slug}_plan.png")
                            } catch (_: ActivityNotFoundException) {
                                sharePlanPngNow(res)
                            }
                        },
                    ) {
                        Icon(Icons.Outlined.FileDownload, contentDescription = null, modifier = Modifier.size(16.dp))
                        Spacer(modifier = Modifier.width(4.dp))
                        Text(stringResource(R.string.tileart_exp_export_png))
                    }
                    MaaOutlinedButton(
                        enabled = !exporting,
                        onClick = {
                            val slug = sanitizeBlueprintSlug(blueprintName)
                            try {
                                exportCsvLauncher.launch("${slug}.csv")
                            } catch (_: ActivityNotFoundException) {
                                shareCsvNow(res)
                            }
                        },
                    ) {
                        Icon(Icons.Outlined.FileDownload, contentDescription = null, modifier = Modifier.size(16.dp))
                        Spacer(modifier = Modifier.width(4.dp))
                        Text(stringResource(R.string.tileart_exp_export_csv))
                    }
                    MaaOutlinedButton(
                        enabled = !exporting,
                        onClick = { sharePlanPngNow(res) },
                    ) {
                        Icon(Icons.Outlined.Share, contentDescription = null, modifier = Modifier.size(16.dp))
                        Spacer(modifier = Modifier.width(4.dp))
                        Text(stringResource(R.string.tileart_exp_share_png))
                    }
                }
            }

            OutlinedTextField(
                value = blueprintName,
                onValueChange = { blueprintName = it.take(48) },
                label = { Text(stringResource(R.string.blueprint_img_name_label)) },
                singleLine = true,
                modifier = Modifier.fillMaxWidth(),
            )

            // 画布自由宽/高输入（1..160）+ 锁定原图宽高比开关
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Icon(
                    imageVector = if (lockAspectRatio) Icons.Outlined.Link else Icons.Outlined.LinkOff,
                    contentDescription = null,
                    tint = if (lockAspectRatio) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.size(18.dp),
                )
                Text(
                    text = stringResource(R.string.tileart_exp_lock_aspect_ratio),
                    style = MaterialTheme.typography.bodySmall,
                    modifier = Modifier.weight(1f),
                )
                if (imageBuffer != null) {
                    TextButton(
                        onClick = {
                            val buf = imageBuffer ?: return@TextButton
                            val curW = parsedWidth ?: BlueprintPaletteMatcher.DEFAULT_CANVAS_SIDE
                            val locked = BlueprintPaletteMatcher.computeLockedDimensions(
                                srcWidth = buf.width,
                                srcHeight = buf.height,
                                editedValue = curW,
                                editedAxis = LockedDimensionAxis.WIDTH,
                            )
                            widthText = locked.width.toString()
                            heightText = locked.height.toString()
                            clampedRawHint = if (locked.clamped) locked.rawComputed else null
                        },
                    ) {
                        Text(
                            text = stringResource(R.string.tileart_exp_lock_aspect_sync),
                            style = MaterialTheme.typography.labelSmall,
                        )
                    }
                }
                Switch(
                    checked = lockAspectRatio,
                    onCheckedChange = { checked ->
                        lockAspectRatio = checked
                        if (checked) {
                            val buf = imageBuffer
                            val curW = parsedWidth
                            if (buf != null && curW != null) {
                                val locked = BlueprintPaletteMatcher.computeLockedDimensions(
                                    srcWidth = buf.width,
                                    srcHeight = buf.height,
                                    editedValue = curW,
                                    editedAxis = LockedDimensionAxis.WIDTH,
                                )
                                heightText = locked.height.toString()
                                clampedRawHint = if (locked.clamped) locked.rawComputed else null
                            }
                        } else {
                            clampedRawHint = null
                        }
                    },
                )
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                OutlinedTextField(
                    value = widthText,
                    onValueChange = ::applyWidthEdit,
                    label = { Text(stringResource(R.string.tileart_exp_width_label)) },
                    singleLine = true,
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                    modifier = Modifier.weight(1f),
                )
                OutlinedTextField(
                    value = heightText,
                    onValueChange = ::applyHeightEdit,
                    label = { Text(stringResource(R.string.tileart_exp_height_label)) },
                    singleLine = true,
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                    modifier = Modifier.weight(1f),
                )
            }

            clampedRawHint?.let { rawVal ->
                Text(
                    text = stringResource(R.string.tileart_exp_dimension_clamped_hint, rawVal),
                    style = MaterialTheme.typography.labelSmall,
                    color = MaaTheme.palette.warning.content,
                )
            }

            if (parsedWidth != null && parsedHeight != null && parsedWidth * parsedHeight >= 6400) {
                Text(
                    text = stringResource(
                        R.string.tileart_exp_large_canvas_hint,
                        parsedWidth,
                        parsedHeight,
                        parsedWidth * parsedHeight,
                    ),
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }

            Text(
                text = stringResource(R.string.tileart_exp_presets_label),
                style = MaterialTheme.typography.labelMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                val activeMax = max(parsedWidth ?: 0, parsedHeight ?: 0)
                for (sz in BlueprintPaletteMatcher.CANVAS_SIZE_PRESETS) {
                    val isPresetSelected = if (lockAspectRatio && imageBuffer != null) {
                        activeMax == sz
                    } else {
                        parsedWidth == sz && parsedHeight == sz
                    }
                    MaaChoiceChip(
                        label = "${sz}×${sz}",
                        selected = isPresetSelected,
                        onClick = { applyPresetSize(sz) },
                    )
                }
            }

            Text(
                text = stringResource(R.string.blueprint_img_anchor_label),
                style = MaterialTheme.typography.labelMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                OutlinedTextField(
                    value = anchorGxText,
                    onValueChange = { anchorGxText = it.filter { ch -> ch.isDigit() || ch == '-' }.take(6) },
                    label = { Text("gx") },
                    singleLine = true,
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                    modifier = Modifier.weight(1f),
                )
                OutlinedTextField(
                    value = anchorGzText,
                    onValueChange = { anchorGzText = it.filter { ch -> ch.isDigit() || ch == '-' }.take(6) },
                    label = { Text("gz") },
                    singleLine = true,
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                    modifier = Modifier.weight(1f),
                )
            }

            Text(
                text = stringResource(R.string.blueprint_img_metric_label),
                style = MaterialTheme.typography.labelMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                MaaChoiceChip(
                    label = stringResource(R.string.blueprint_img_metric_de2000),
                    selected = metric == PaletteDistanceMetric.CIELAB_DE2000,
                    onClick = { metric = PaletteDistanceMetric.CIELAB_DE2000 },
                )
                MaaChoiceChip(
                    label = stringResource(R.string.blueprint_img_metric_rgb),
                    selected = metric == PaletteDistanceMetric.TILEART_WEIGHTED_RGB,
                    onClick = { metric = PaletteDistanceMetric.TILEART_WEIGHTED_RGB },
                )
            }

            Text(
                text = stringResource(R.string.blueprint_img_mode_label),
                style = MaterialTheme.typography.labelMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                MaaChoiceChip(
                    label = stringResource(R.string.blueprint_img_mode_tile),
                    selected = matchMode == PaletteMatchMode.TILE_ONLY,
                    onClick = { matchMode = PaletteMatchMode.TILE_ONLY },
                )
                MaaChoiceChip(
                    label = stringResource(R.string.blueprint_img_mode_both),
                    selected = matchMode == PaletteMatchMode.TILE_AND_STAMP,
                    onClick = { matchMode = PaletteMatchMode.TILE_AND_STAMP },
                )
                MaaChoiceChip(
                    label = stringResource(R.string.blueprint_img_mode_stamp),
                    selected = matchMode == PaletteMatchMode.STAMP_ONLY,
                    onClick = { matchMode = PaletteMatchMode.STAMP_ONLY },
                )
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Text(
                    text = stringResource(R.string.blueprint_img_despeckle),
                    style = MaterialTheme.typography.bodySmall,
                    modifier = Modifier
                        .weight(1f)
                        .padding(end = 8.dp),
                )
                Switch(checked = despeckle, onCheckedChange = { despeckle = it })
            }

            MaaOutlinedButton(
                onClick = { showMaterialFilter = true },
                modifier = Modifier.fillMaxWidth(),
            ) {
                Icon(Icons.Outlined.Tune, contentDescription = null, modifier = Modifier.size(16.dp))
                Spacer(modifier = Modifier.width(6.dp))
                val activeCount = if (allowedMaterialIds.isEmpty()) catalog.size else allowedMaterialIds.size
                Text(stringResource(R.string.blueprint_img_limit_materials, activeCount, catalog.size))
            }

            MaaButton(
                enabled = matchResult != null && !matching && !saving,
                onClick = {
                    val res = matchResult ?: return@MaaButton
                    saving = true
                    errorMessage = null
                    scope.launch {
                        val finalName = blueprintName.trim().ifEmpty { res.document.blueprintId }
                        val saved = withContext(MaaDispatchers.IO) {
                            packStore.saveDocument(
                                document = res.document,
                                name = finalName,
                                source = BlueprintPackSource.USER_UPLOAD,
                                packIdOverride = null,
                                activate = true,
                            )
                        }
                        saving = false
                        when (saved) {
                            is BlueprintPackImportResult.Success -> onImported(saved.meta)
                            is BlueprintPackImportResult.Failure -> {
                                errorMessage = context.getString(
                                    R.string.blueprint_editor_save_failed,
                                    saved.message,
                                )
                            }
                        }
                    }
                },
                modifier = Modifier.fillMaxWidth(),
            ) {
                if (saving) {
                    CircularProgressIndicator(
                        modifier = Modifier.size(16.dp),
                        strokeWidth = 2.dp,
                        color = MaterialTheme.colorScheme.onPrimary,
                    )
                    Spacer(modifier = Modifier.width(6.dp))
                }
                Text(stringResource(R.string.blueprint_img_save_action))
            }
        }
    }

    if (showMaterialFilter) {
        val currentSelection = allowedMaterialIds.ifEmpty { catalog.map { it.id }.toSet() }
        BlueprintUnlockedMaterialsDialog(
            materials = catalog,
            initialSelected = currentSelection,
            usedIds = currentSelection,
            daylightPreview = true,
            confirmLabel = { count -> stringResource(R.string.blueprint_img_limit_materials, count, catalog.size) },
            onConfirm = { selected ->
                showMaterialFilter = false
                allowedMaterialIds = if (selected.size >= catalog.size) emptySet() else selected
            },
            onDismiss = { showMaterialFilter = false },
        )
    }
}

@Composable
private fun BlueprintRoadCanvas(
    bounds: BlueprintCanvasBounds,
    materialById: Map<String, RoadMaterialSpec>,
    stampById: Map<String, RoadStampSpec>,
    daylightPreview: Boolean,
    highlightedMaterialIds: Set<String>,
    interactiveTool: BlueprintCanvasTool,
    scale: Float,
    pan: Offset,
    onTransform: (zoomDelta: Float, panDelta: Offset) -> Unit,
    onPaintCell: (WorldCell) -> Unit,
    modifier: Modifier = Modifier,
) {
    val bgGrass = Color(0xFF96CA68).copy(alpha = 0.16f)
    val gridBg = MaterialTheme.colorScheme.surfaceContainerLowest
    val gridLine = MaterialTheme.colorScheme.outline.copy(alpha = 0.45f)
    val gridOuterBorder = MaterialTheme.colorScheme.outline.copy(alpha = 0.72f)
    val keepFill = Color(0xFFE53935).copy(alpha = 0.26f)
    val keepStroke = Color(0xFFD32F2F)
    val stampInk = Color(0xFFFFFBF1)

    fun mapOffsetToCell(pos: Offset, canvasSize: Size): WorldCell? {
        val pad = 12f
        val availW = (canvasSize.width - pad * 2f).coerceAtLeast(1f)
        val availH = (canvasSize.height - pad * 2f).coerceAtLeast(1f)
        val baseCell = min(availW / bounds.gridWidth, availH / bounds.gridHeight)
        val cellPx = (baseCell * scale).coerceAtLeast(2f)
        val contentW = bounds.gridWidth * cellPx
        val contentH = bounds.gridHeight * cellPx
        val originX = (canvasSize.width - contentW) * 0.5f + pan.x
        val originY = (canvasSize.height - contentH) * 0.5f + pan.y
        val col = floor((pos.x - originX) / cellPx).toInt()
        val row = floor((pos.y - originY) / cellPx).toInt()
        if (col !in 0 until bounds.gridWidth || row !in 0 until bounds.gridHeight) return null
        return WorldCell(gx = bounds.minGx + col, gz = bounds.maxGz - row)
    }

    val gestureModifier = if (interactiveTool == BlueprintCanvasTool.PAN_ZOOM) {
        Modifier.pointerInput(bounds, interactiveTool) {
            detectTransformGestures { _, panDelta, zoomDelta, _ ->
                onTransform(zoomDelta, panDelta)
            }
        }
    } else {
        Modifier
            .pointerInput(bounds, interactiveTool, scale, pan) {
                detectTapGestures { offset ->
                    mapOffsetToCell(offset, Size(size.width.toFloat(), size.height.toFloat()))?.let(onPaintCell)
                }
            }
            .pointerInput(bounds, interactiveTool, scale, pan) {
                var lastPainted: WorldCell? = null
                detectDragGestures(
                    onDragStart = { offset ->
                        val cell = mapOffsetToCell(offset, Size(size.width.toFloat(), size.height.toFloat()))
                        lastPainted = cell
                        if (cell != null) onPaintCell(cell)
                    },
                    onDragEnd = { lastPainted = null },
                    onDragCancel = { lastPainted = null },
                    onDrag = { change, _ ->
                        val cell = mapOffsetToCell(change.position, Size(size.width.toFloat(), size.height.toFloat()))
                        if (cell != null && cell != lastPainted) {
                            lastPainted = cell
                            onPaintCell(cell)
                        }
                    },
                )
            }
    }

    Canvas(modifier = modifier.then(gestureModifier)) {
        clipRect {
            drawRect(color = gridBg)
            val pad = 12f
            val availW = (size.width - pad * 2f).coerceAtLeast(1f)
            val availH = (size.height - pad * 2f).coerceAtLeast(1f)
            val baseCell = min(availW / bounds.gridWidth, availH / bounds.gridHeight)
            val cellPx = (baseCell * scale).coerceAtLeast(2f)
            val contentW = bounds.gridWidth * cellPx
            val contentH = bounds.gridHeight * cellPx
            val originX = (size.width - contentW) * 0.5f + pan.x
            val originY = (size.height - contentH) * 0.5f + pan.y
            drawRect(
                color = bgGrass,
                topLeft = Offset(originX, originY),
                size = Size(contentW, contentH),
            )

            // 1. 绘制铺装路砖与有向白线印花
            for ((wc, visual) in bounds.cellMap) {
                val col = wc.gx - bounds.minGx
                val row = bounds.maxGz - wc.gz
                val x = originX + col * cellPx
                val y = originY + row * cellPx
                if (x + cellPx < 0f || x > size.width || y + cellPx < 0f || y > size.height) continue

                val spec = materialById[visual.materialId]
                val rawColor = Color(
                    when {
                        spec == null -> 0xFF9E9E9E.toInt()
                        daylightPreview -> spec.previewArgb()
                        else -> spec.matchArgb()
                    },
                )
                val hasHighlightFilter = highlightedMaterialIds.isNotEmpty()
                val isHighlighted = hasHighlightFilter && (visual.materialId in highlightedMaterialIds)
                val alpha = when {
                    !hasHighlightFilter -> 1f
                    isHighlighted -> 1f
                    else -> 0.20f
                }
                drawRect(
                    color = rawColor.copy(alpha = alpha),
                    topLeft = Offset(x, y),
                    size = Size(cellPx, cellPx),
                )

                val stamp = visual.stampId?.let { stampById[it] }
                if (stamp != null && cellPx >= 5f) {
                    val strokeW = (cellPx * 0.20f).coerceIn(1f, 6f)
                    val cx = x + cellPx * 0.5f
                    val cy = y + cellPx * 0.5f
                    val ink = stampInk.copy(alpha = alpha)
                    val hasN = (stamp.mask and 1) != 0
                    val hasE = (stamp.mask and 2) != 0
                    val hasS = (stamp.mask and 4) != 0
                    val hasW = (stamp.mask and 8) != 0
                    if (stamp.type == "arc") {
                        val p1 = when {
                            hasN -> Offset(cx, y)
                            hasS -> Offset(cx, y + cellPx)
                            else -> Offset(cx, cy)
                        }
                        val p2 = when {
                            hasE -> Offset(x + cellPx, cy)
                            hasW -> Offset(x, cy)
                            else -> Offset(cx, cy)
                        }
                        val path = Path().apply {
                            moveTo(p1.x, p1.y)
                            quadraticTo(cx, cy, p2.x, p2.y)
                        }
                        drawPath(path = path, color = ink, style = Stroke(width = strokeW, cap = StrokeCap.Round))
                    } else {
                        if (hasN) drawLine(ink, Offset(cx, cy), Offset(cx, y), strokeW, StrokeCap.Round)
                        if (hasE) drawLine(ink, Offset(cx, cy), Offset(x + cellPx, cy), strokeW, StrokeCap.Round)
                        if (hasS) drawLine(ink, Offset(cx, cy), Offset(cx, y + cellPx), strokeW, StrokeCap.Round)
                        if (hasW) drawLine(ink, Offset(cx, cy), Offset(x, cy), strokeW, StrokeCap.Round)
                    }
                }

                if (isHighlighted) {
                    drawRect(
                        color = Color.White,
                        topLeft = Offset(x + 0.5f, y + 0.5f),
                        size = Size((cellPx - 1f).coerceAtLeast(1f), (cellPx - 1f).coerceAtLeast(1f)),
                        style = Stroke(width = (cellPx * 0.14f).coerceIn(1.2f, 3f)),
                    )
                }
            }

            // 2. 绘制 KEEP 保护区斜纹警示层
            for (wc in bounds.protectedSet) {
                val col = wc.gx - bounds.minGx
                val row = bounds.maxGz - wc.gz
                val x = originX + col * cellPx
                val y = originY + row * cellPx
                if (x + cellPx < 0f || x > size.width || y + cellPx < 0f || y > size.height) continue
                drawRect(color = keepFill, topLeft = Offset(x, y), size = Size(cellPx, cellPx))
                if (cellPx >= 6f) {
                    drawLine(keepStroke, Offset(x, y + cellPx), Offset(x + cellPx, y), strokeWidth = 1.2f)
                    drawRect(
                        color = keepStroke.copy(alpha = 0.7f),
                        topLeft = Offset(x, y),
                        size = Size(cellPx, cellPx),
                        style = Stroke(width = 1f),
                    )
                }
            }

            // 3. 格线与有效视口外框（暗/亮双主题下清晰分辨空白网格范围）
            if (cellPx >= 6f) {
                for (c in 0..bounds.gridWidth) {
                    val x = originX + c * cellPx
                    drawLine(gridLine, Offset(x, originY), Offset(x, originY + contentH), strokeWidth = 0.9f)
                }
                for (r in 0..bounds.gridHeight) {
                    val y = originY + r * cellPx
                    drawLine(gridLine, Offset(originX, y), Offset(originX + contentW, y), strokeWidth = 0.9f)
                }
            }
            drawRect(
                color = gridOuterBorder,
                topLeft = Offset(originX, originY),
                size = Size(contentW, contentH),
                style = Stroke(width = 1.4f),
            )
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun BlueprintMaterialPickerDialog(
    title: String,
    materials: List<RoadMaterialSpec>,
    daylightPreview: Boolean,
    selectedMaterialId: String?,
    allowClear: Boolean,
    onSelect: (materialId: String?) -> Unit,
    onDismiss: () -> Unit,
) {
    var search by remember { mutableStateOf("") }
    var selectedGroup by remember { mutableStateOf<String?>(null) }

    val filtered = remember(materials, search, selectedGroup) {
        val q = search.trim().lowercase(Locale.ROOT)
        materials.filter { m ->
            val groupOk = selectedGroup == null || m.colorGroup.equals(selectedGroup, ignoreCase = true)
            val queryOk = q.isEmpty() ||
                m.nameZh.lowercase(Locale.ROOT).contains(q) ||
                m.nameEn.lowercase(Locale.ROOT).contains(q) ||
                m.id.lowercase(Locale.ROOT).contains(q) ||
                m.csvCode.lowercase(Locale.ROOT) == q
            groupOk && queryOk
        }
    }

    Dialog(
        onDismissRequest = onDismiss,
        properties = DialogProperties(usePlatformDefaultWidth = false),
    ) {
        Surface(
            modifier = Modifier
                .fillMaxWidth(0.92f)
                .widthIn(max = 760.dp)
                .heightIn(max = 520.dp),
            shape = RoundedCornerShape(MaaTheme.style.radii.card),
            color = MaterialTheme.colorScheme.surfaceContainerHigh,
            tonalElevation = 6.dp,
            border = BorderStroke(MaaDesignTokens.Separator.thickness, MaterialTheme.colorScheme.outlineVariant),
        ) {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = 16.dp, vertical = 12.dp),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                // 标题与内联清除按钮同行，最大化纵向列表空间
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Text(
                        text = title,
                        style = MaterialTheme.typography.titleMedium,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.weight(1f),
                    )
                    if (allowClear) {
                        TextButton(
                            onClick = { onSelect(null) },
                            colors = ButtonDefaults.textButtonColors(contentColor = MaterialTheme.colorScheme.error),
                        ) {
                            Icon(Icons.Outlined.DeleteSweep, contentDescription = null, modifier = Modifier.size(16.dp))
                            Spacer(modifier = Modifier.width(4.dp))
                            Text(
                                text = stringResource(R.string.blueprint_picker_clear_action),
                                maxLines = 1,
                            )
                        }
                    }
                    TextButton(onClick = onDismiss) {
                        Text(stringResource(R.string.dialog_cancel))
                    }
                }

                // 搜索框 + 单行可横滑色系筛选芯片
                OutlinedTextField(
                    value = search,
                    onValueChange = { search = it },
                    placeholder = { Text(stringResource(R.string.blueprint_picker_search_hint)) },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
                LazyRow(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    item(key = "all") {
                        MaaChoiceChip(
                            label = stringResource(R.string.blueprint_picker_group_all),
                            selected = selectedGroup == null,
                            onClick = { selectedGroup = null },
                        )
                    }
                    items(BlueprintMaterialCatalog.colorGroups, key = { it }) { g ->
                        MaaChoiceChip(
                            label = colorGroupLabel(g),
                            selected = selectedGroup == g,
                            onClick = { selectedGroup = if (selectedGroup == g) null else g },
                        )
                    }
                }
                HorizontalDivider(thickness = MaaDesignTokens.Separator.thickness)

                // 自适应多列网格（横屏自动排 3 列，竖屏自动排 1~2 列，彻底杜绝行腰斩）
                LazyVerticalGrid(
                    columns = GridCells.Adaptive(minSize = 185.dp),
                    modifier = Modifier
                        .weight(1f)
                        .fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    gridItems(filtered, key = { it.id }) { spec ->
                        val active = spec.id == selectedMaterialId
                        Surface(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clip(RoundedCornerShape(8.dp))
                                .clickable { onSelect(spec.id) },
                            color = if (active) {
                                MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.65f)
                            } else {
                                MaterialTheme.colorScheme.surfaceContainerLow
                            },
                            border = BorderStroke(
                                width = if (active) 1.5.dp else MaaDesignTokens.Separator.thickness,
                                color = if (active) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.outlineVariant,
                            ),
                        ) {
                            Row(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .padding(horizontal = 8.dp, vertical = 6.dp),
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(8.dp),
                            ) {
                                MaterialSwatchBox(
                                    primaryArgb = if (daylightPreview) spec.previewArgb() else spec.matchArgb(),
                                    secondaryArgb = spec.matchArgb(),
                                    sizeDp = 24,
                                )
                                Column(modifier = Modifier.weight(1f)) {
                                    Text(
                                        text = spec.localizedName(),
                                        style = MaterialTheme.typography.bodySmall,
                                        fontWeight = FontWeight.Medium,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                    Text(
                                        text = "#${spec.index} · ${spec.csvCode} · ${colorGroupLabel(spec.colorGroup)}",
                                        style = MaterialTheme.typography.labelSmall,
                                        fontFamily = FontFamily.Monospace,
                                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                                if (active) {
                                    Icon(
                                        imageVector = Icons.Outlined.Check,
                                        contentDescription = null,
                                        tint = MaterialTheme.colorScheme.primary,
                                        modifier = Modifier.size(16.dp),
                                    )
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun BlueprintUnlockedMaterialsDialog(
    materials: List<RoadMaterialSpec>,
    initialSelected: Set<String>,
    usedIds: Set<String>,
    daylightPreview: Boolean,
    confirmLabel: @Composable (Int) -> String,
    onConfirm: (Set<String>) -> Unit,
    onDismiss: () -> Unit,
) {
    var selected by remember(initialSelected) { mutableStateOf(initialSelected) }

    Dialog(
        onDismissRequest = onDismiss,
        properties = DialogProperties(usePlatformDefaultWidth = false),
    ) {
        Surface(
            modifier = Modifier
                .fillMaxWidth(0.92f)
                .widthIn(max = 760.dp)
                .heightIn(max = 520.dp),
            shape = RoundedCornerShape(MaaTheme.style.radii.card),
            color = MaterialTheme.colorScheme.surfaceContainerHigh,
            tonalElevation = 6.dp,
            border = BorderStroke(MaaDesignTokens.Separator.thickness, MaterialTheme.colorScheme.outlineVariant),
        ) {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = 16.dp, vertical = 12.dp),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Text(
                    text = stringResource(R.string.blueprint_unlocked_dialog_title),
                    style = MaterialTheme.typography.titleMedium,
                )
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Text(
                        text = stringResource(R.string.blueprint_unlocked_dialog_hint),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.weight(1f),
                    )
                    TextButton(onClick = { selected = materials.map { it.id }.toSet() }) {
                        Text(stringResource(R.string.blueprint_unlocked_select_all))
                    }
                    if (usedIds.isNotEmpty()) {
                        TextButton(onClick = { selected = usedIds }) {
                            Text(stringResource(R.string.blueprint_unlocked_select_used))
                        }
                    }
                }
                HorizontalDivider(thickness = MaaDesignTokens.Separator.thickness)
                LazyVerticalGrid(
                    columns = GridCells.Adaptive(minSize = 180.dp),
                    modifier = Modifier
                        .weight(1f)
                        .fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    gridItems(materials, key = { it.id }) { spec ->
                        val checked = spec.id in selected
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clip(RoundedCornerShape(6.dp))
                                .clickable {
                                    selected = if (checked) selected - spec.id else selected + spec.id
                                }
                                .padding(horizontal = 2.dp, vertical = 2.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            Checkbox(
                                checked = checked,
                                onCheckedChange = { isChecked ->
                                    selected = if (isChecked) selected + spec.id else selected - spec.id
                                },
                            )
                            MaterialSwatchBox(
                                primaryArgb = if (daylightPreview) spec.previewArgb() else spec.matchArgb(),
                                secondaryArgb = spec.matchArgb(),
                                sizeDp = 18,
                            )
                            Text(
                                text = spec.localizedName(),
                                style = MaterialTheme.typography.bodySmall,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                                modifier = Modifier.weight(1f),
                            )
                        }
                    }
                }
                HorizontalDivider(thickness = MaaDesignTokens.Separator.thickness)
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.End,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    TextButton(onClick = onDismiss) {
                        Text(stringResource(R.string.dialog_cancel))
                    }
                    Spacer(modifier = Modifier.width(8.dp))
                    MaaButton(
                        enabled = selected.isNotEmpty(),
                        onClick = { onConfirm(selected) },
                    ) {
                        Text(confirmLabel(selected.size))
                    }
                }
            }
        }
    }
}

@Composable
private fun MaterialSwatchBox(
    primaryArgb: Int,
    secondaryArgb: Int,
    sizeDp: Int,
) {
    Box(
        modifier = Modifier
            .size(sizeDp.dp)
            .clip(RoundedCornerShape(5.dp))
            .background(Color(primaryArgb))
            .border(1.dp, MaterialTheme.colorScheme.outline.copy(alpha = 0.55f), RoundedCornerShape(5.dp)),
    ) {
        if (primaryArgb != secondaryArgb) {
            Box(
                modifier = Modifier
                    .align(Alignment.BottomEnd)
                    .size((sizeDp * 0.38f).dp)
                    .background(Color(secondaryArgb)),
            )
        }
    }
}

private fun decodeUriToArgbBuffer(
    context: Context,
    uri: Uri,
    maxEdgePx: Int,
): DecodedImageBuffer? {
    val fileName = resolveImageDisplayName(context, uri)
    val boundsOpts = BitmapFactory.Options().apply { inJustDecodeBounds = true }
    context.contentResolver.openInputStream(uri)?.use { stream ->
        BitmapFactory.decodeStream(stream, null, boundsOpts)
    } ?: return null
    val rawW = boundsOpts.outWidth
    val rawH = boundsOpts.outHeight
    if (rawW <= 0 || rawH <= 0) return null

    var sampleSize = 1
    while ((rawW / sampleSize) > maxEdgePx * 2 || (rawH / sampleSize) > maxEdgePx * 2) {
        sampleSize *= 2
    }
    val decodeOpts = BitmapFactory.Options().apply {
        inSampleSize = sampleSize
        inPreferredConfig = Bitmap.Config.ARGB_8888
    }
    val rawBitmap = context.contentResolver.openInputStream(uri)?.use { stream ->
        BitmapFactory.decodeStream(stream, null, decodeOpts)
    } ?: return null

    val scaledBitmap = if (rawBitmap.width > maxEdgePx || rawBitmap.height > maxEdgePx) {
        val ratio = min(maxEdgePx.toFloat() / rawBitmap.width, maxEdgePx.toFloat() / rawBitmap.height)
        val w = max(1, (rawBitmap.width * ratio).toInt())
        val h = max(1, (rawBitmap.height * ratio).toInt())
        val scaled = Bitmap.createScaledBitmap(rawBitmap, w, h, true)
        if (scaled !== rawBitmap) rawBitmap.recycle()
        scaled
    } else {
        rawBitmap
    }

    val w = scaledBitmap.width
    val h = scaledBitmap.height
    val pixels = IntArray(w * h)
    scaledBitmap.getPixels(pixels, 0, w, 0, 0, w, h)
    scaledBitmap.recycle()
    return DecodedImageBuffer(fileName = fileName, width = w, height = h, argbPixels = pixels)
}

private fun resolveImageDisplayName(context: Context, uri: Uri): String {
    val queried = runCatching {
        context.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
            if (c.moveToFirst()) c.getString(0) else null
        }
    }.getOrNull()
    return queried?.trim()?.takeIf { it.isNotEmpty() } ?: "road_art.png"
}

private fun sanitizeBlueprintSlug(raw: String): String {
    val cleaned = raw.trim().lowercase(Locale.ROOT).replace(Regex("[^a-z0-9_-]+"), "_").trim('_')
    return cleaned.ifEmpty { "palette_matched_road" }.take(40)
}

private fun buildLocalizedCsvLabels(context: Context): TileArtCsvLabels = TileArtCsvLabels(
    rowHeader = context.getString(R.string.tileart_exp_csv_col_row),
    colHeader = context.getString(R.string.tileart_exp_csv_col_col),
    codeHeader = context.getString(R.string.tileart_exp_csv_col_code),
    materialHeader = context.getString(R.string.tileart_exp_csv_col_material),
    stampHeader = context.getString(R.string.tileart_exp_csv_col_stamp),
    armsHeader = context.getString(R.string.tileart_exp_csv_col_arms),
    armNorth = context.getString(R.string.tileart_exp_csv_arm_n),
    armEast = context.getString(R.string.tileart_exp_csv_arm_e),
    armSouth = context.getString(R.string.tileart_exp_csv_arm_s),
    armWest = context.getString(R.string.tileart_exp_csv_arm_w),
    useChineseMaterialNames = isChineseLocale(),
)

private fun writeBytesToUri(context: Context, uri: Uri, bytes: ByteArray) {
    val stream = context.contentResolver.openOutputStream(uri)
        ?: error("Unable to open destination URI for writing.")
    stream.use { out ->
        out.write(bytes)
        out.flush()
    }
}

private suspend fun shareTileArtFile(
    context: Context,
    fileName: String,
    mimeType: String,
    chooserTitle: String,
    bytes: ByteArray,
) {
    val file = withContext(MaaDispatchers.IO) {
        val dir = File(context.cacheDir, "tileart_exports").apply { mkdirs() }
        val safeName = fileName.replace(Regex("[^A-Za-z0-9._-]+"), "_").ifBlank { "tile_art_export" }
        File(dir, safeName).also { f -> f.writeBytes(bytes) }
    }
    val uri = FileProvider.getUriForFile(context, "${context.packageName}.fileprovider", file)
    val intent = Intent(Intent.ACTION_SEND).apply {
        type = mimeType
        putExtra(Intent.EXTRA_STREAM, uri)
        addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
    }
    val chooser = Intent.createChooser(intent, chooserTitle).apply {
        addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
    }
    try {
        context.startActivity(chooser)
    } catch (_: ActivityNotFoundException) {
        Toast.makeText(context, R.string.blueprint_mgr_picker_unavailable, Toast.LENGTH_SHORT).show()
    }
}
