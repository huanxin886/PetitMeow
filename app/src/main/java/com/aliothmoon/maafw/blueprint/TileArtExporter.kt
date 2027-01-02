package com.aliothmoon.maafw.blueprint

import java.io.ByteArrayOutputStream
import java.io.DataOutputStream
import java.util.Locale
import java.util.zip.CRC32
import java.util.zip.Deflater
import kotlin.math.abs
import kotlin.math.ceil
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt

enum class TileArtCsvFormat {
    /** 对齐电脑端 `tileArt` 的 6 列明细表（行,列,地砖编号,地砖名称,印花,朝向）。 */
    ROW_LIST,

    /** 紧凑二维矩阵 CSV（支持空位 `.` 与 `编号:印花` 复合令牌，供快速浏览或二次导入）。 */
    MATRIX_2D,
}

enum class TileArtRenderMode {
    /** 施工图模式：带 1 基坐标轴、5/10 格主辅网格、格内地砖编号与底部图例用量表。 */
    CONSTRUCTION_PLAN,

    /** 纯预览模式：仅渲染画布与印花（同样支持多选材质高亮过滤）。 */
    PREVIEW,
}

/**
 * CSV 导出文案配置（默认纯英文 ASCII，界面调用时可由 `strings.xml` 传入本地化表头与方位字）。
 */
data class TileArtCsvLabels(
    val rowHeader: String = "row",
    val colHeader: String = "col",
    val codeHeader: String = "code",
    val materialHeader: String = "material",
    val stampHeader: String = "stamp",
    val armsHeader: String = "arms",
    val armNorth: String = "N",
    val armEast: String = "E",
    val armSouth: String = "S",
    val armWest: String = "W",
    val useChineseMaterialNames: Boolean = false,
)

data class TileArtPngOptions(
    val mode: TileArtRenderMode = TileArtRenderMode.CONSTRUCTION_PLAN,
    val daylightPreview: Boolean = true,
    /** 非空时高亮集合内全部材质，其余非选中材质自动降亮柔化；空集合表示全部高亮。 */
    val highlightedMaterialIds: Set<String> = emptySet(),
    val showStamps: Boolean = true,
    val showGridLines: Boolean = true,
    val showCellCodes: Boolean = true,
    /** 0 表示按画布尺寸自适应安全像素密度（兼容 160×160 防 OOM）。 */
    val requestedCellPx: Int = 0,
    val title: String = "",
)

data class TileArtGridSnapshot(
    val width: Int,
    val height: Int,
    val cells: List<MatchedGridCell>,
    val materialCounts: Map<String, Int>,
    val stampCount: Int,
)

data class RenderedTileArtImage(
    val widthPx: Int,
    val heightPx: Int,
    val cellPx: Int,
    val gridWidth: Int,
    val gridHeight: Int,
    val gridOriginX: Int,
    val gridOriginY: Int,
    /** 0x00RRGGBB 行优先像素数组，长度为 `widthPx * heightPx`。 */
    val rgbPixels: IntArray,
)

data class TileArtPngArtifact(
    val widthPx: Int,
    val heightPx: Int,
    val cellPx: Int,
    val gridWidth: Int,
    val gridHeight: Int,
    val highlightedMaterialIds: Set<String>,
    val pngBytes: ByteArray,
)

/**
 * 星球地砖 / 拼豆设计器导出引擎（纯 JVM 零 Android 依赖，支持 160×160 大画布安全导出）：
 *
 * - 导出兼容电脑端 `tileArt` 格式的 `.csv`（明细表 + 紧凑 2D 矩阵，与 `BlueprintPaletteMatcher.importRoadPlanOrCsv` 双向无损互通）；
 * - 导出带坐标标尺、网格、有向白线印花与底部色卡图例的施工图 `.png`（内置 5×7 点阵字体与纯 JVM RFC-2083 PNG 编码器）；
 * - 支持按多选材质集合高亮渲染预览/施工图，便于大画布分材质施工。
 */
object TileArtExporter {
    const val MAX_EXPORT_DIMENSION_PX: Int = 2400
    const val MAX_EXPORT_PIXELS: Int = 4_800_000

    private const val COLOR_SHEET_BG = 0xF7F8FA
    private const val COLOR_CANVAS_GRASS = 0xDCECC8
    private const val COLOR_DIM_TARGET = 0xEEF0F2
    private const val COLOR_GRID_MINOR = 0xB8C2CC
    private const val COLOR_GRID_MAJOR_5 = 0x6B7785
    private const val COLOR_GRID_MAJOR_10 = 0x263238
    private const val COLOR_BORDER = 0x1E293B
    private const val COLOR_TEXT_PRIMARY = 0x1E293B
    private const val COLOR_TEXT_MUTED = 0x5C6B7A
    private const val COLOR_STAMP_INK = 0xFFFBF1
    private const val COLOR_LEGEND_CARD_BG = 0xFFFFFF
    private const val COLOR_LEGEND_CARD_BORDER = 0xD0D7DE
    private const val COLOR_HIGHLIGHT_ACCENT = 0x1D4ED8

    fun fromMatchResult(result: PaletteMatchResult): TileArtGridSnapshot = TileArtGridSnapshot(
        width = result.width.coerceAtLeast(1),
        height = result.height.coerceAtLeast(1),
        cells = result.cells,
        materialCounts = result.materialCounts,
        stampCount = result.stampCount,
    )

    /** 将规范 `BlueprintDocument` 展开为导出用规则网格（保留材质与印花，自动按包围盒归一化至 0 基行列）。 */
    fun fromDocument(document: BlueprintDocument): TileArtGridSnapshot {
        val visualByCell = LinkedHashMap<WorldCell, Pair<String, String?>>()
        var minGx = Int.MAX_VALUE
        var maxGx = Int.MIN_VALUE
        var minGz = Int.MAX_VALUE
        var maxGz = Int.MIN_VALUE
        for (target in document.targets) {
            val matId = target.set.materialId?.takeIf { it.isNotBlank() } ?: continue
            val stampId = target.set.stampId?.takeIf { it.isNotBlank() }
            for (wc in target.footprintCells()) {
                visualByCell[wc] = matId to stampId
                if (wc.gx < minGx) minGx = wc.gx
                if (wc.gx > maxGx) maxGx = wc.gx
                if (wc.gz < minGz) minGz = wc.gz
                if (wc.gz > maxGz) maxGz = wc.gz
            }
        }
        if (visualByCell.isEmpty()) {
            return TileArtGridSnapshot(
                width = 1,
                height = 1,
                cells = emptyList(),
                materialCounts = emptyMap(),
                stampCount = 0,
            )
        }
        val width = (maxGx - minGx + 1).coerceIn(1, BlueprintPaletteMatcher.MAX_CANVAS_SIDE)
        val height = (maxGz - minGz + 1).coerceIn(1, BlueprintPaletteMatcher.MAX_CANVAS_SIDE)
        val cells = ArrayList<MatchedGridCell>(visualByCell.size)
        val counts = LinkedHashMap<String, Int>()
        var stampTotal = 0
        for (row in 0 until height) {
            val gz = maxGz - row
            for (col in 0 until width) {
                val gx = minGx + col
                val pair = visualByCell[WorldCell(gx, gz)] ?: continue
                counts[pair.first] = (counts[pair.first] ?: 0) + 1
                if (pair.second != null) stampTotal++
                cells += MatchedGridCell(
                    col = col,
                    row = row,
                    gx = gx,
                    gz = gz,
                    materialId = pair.first,
                    stampId = pair.second,
                )
            }
        }
        return TileArtGridSnapshot(
            width = width,
            height = height,
            cells = cells,
            materialCounts = counts,
            stampCount = stampTotal,
        )
    }

    /** 按网格尺寸自适应选择单格像素，确保 160×160 大画布仍严格受限于内存上限。 */
    fun chooseAdaptiveCellPx(
        gridWidth: Int,
        gridHeight: Int,
        requestedCellPx: Int = 0,
        mode: TileArtRenderMode = TileArtRenderMode.CONSTRUCTION_PLAN,
    ): Int {
        val maxSide = max(gridWidth, gridHeight).coerceAtLeast(1)
        val autoCell = when {
            maxSide <= 24 -> 28
            maxSide <= 48 -> 22
            maxSide <= 80 -> 16
            maxSide <= 120 -> 12
            else -> 10
        }
        val desired = if (requestedCellPx > 0) requestedCellPx.coerceIn(4, 48) else autoCell
        val overhead = if (mode == TileArtRenderMode.CONSTRUCTION_PLAN) 120 else 24
        val maxAllowedByWidth = ((MAX_EXPORT_DIMENSION_PX - overhead) / gridWidth.coerceAtLeast(1)).coerceAtLeast(4)
        val maxAllowedByHeight = ((MAX_EXPORT_DIMENSION_PX - overhead - 240) / gridHeight.coerceAtLeast(1)).coerceAtLeast(4)
        return min(desired, min(maxAllowedByWidth, maxAllowedByHeight)).coerceAtLeast(4)
    }

    fun exportCsv(
        result: PaletteMatchResult,
        format: TileArtCsvFormat = TileArtCsvFormat.ROW_LIST,
        catalog: List<RoadMaterialSpec> = BlueprintMaterialCatalog.builtInMaterials,
        stamps: List<RoadStampSpec> = BlueprintMaterialCatalog.builtInStamps,
        labels: TileArtCsvLabels = TileArtCsvLabels(),
    ): String = exportCsv(fromMatchResult(result), format, catalog, stamps, labels)

    fun exportCsv(
        document: BlueprintDocument,
        format: TileArtCsvFormat = TileArtCsvFormat.ROW_LIST,
        catalog: List<RoadMaterialSpec> = BlueprintMaterialCatalog.builtInMaterials,
        stamps: List<RoadStampSpec> = BlueprintMaterialCatalog.builtInStamps,
        labels: TileArtCsvLabels = TileArtCsvLabels(),
    ): String = exportCsv(fromDocument(document), format, catalog, stamps, labels)

    /**
     * 导出兼容电脑端 `tileArt` 的 CSV 文本（与 `BlueprintPaletteMatcher.importRoadPlanOrCsv` 双向兼容）。
     */
    fun exportCsv(
        snapshot: TileArtGridSnapshot,
        format: TileArtCsvFormat = TileArtCsvFormat.ROW_LIST,
        catalog: List<RoadMaterialSpec> = BlueprintMaterialCatalog.builtInMaterials,
        stamps: List<RoadStampSpec> = BlueprintMaterialCatalog.builtInStamps,
        labels: TileArtCsvLabels = TileArtCsvLabels(),
    ): String {
        val matById = catalog.associateBy { it.id }
        val stampById = stamps.associateBy { it.id }
        return when (format) {
            TileArtCsvFormat.ROW_LIST -> exportRowListCsv(snapshot, matById, stampById, labels)
            TileArtCsvFormat.MATRIX_2D -> exportMatrix2dCsv(snapshot, matById, stampById)
        }
    }

    private fun exportRowListCsv(
        snapshot: TileArtGridSnapshot,
        matById: Map<String, RoadMaterialSpec>,
        stampById: Map<String, RoadStampSpec>,
        labels: TileArtCsvLabels,
    ): String {
        val sb = StringBuilder(max(128, snapshot.cells.size * 28))
        sb.append(csvEscape(labels.rowHeader)).append(',')
            .append(csvEscape(labels.colHeader)).append(',')
            .append(csvEscape(labels.codeHeader)).append(',')
            .append(csvEscape(labels.materialHeader)).append(',')
            .append(csvEscape(labels.stampHeader)).append(',')
            .append(csvEscape(labels.armsHeader)).append('\n')

        val sorted = snapshot.cells
            .filter { !it.locked && !it.materialId.isNullOrBlank() }
            .sortedWith(compareBy<MatchedGridCell> { it.row }.thenBy { it.col })

        for (cell in sorted) {
            val matId = cell.materialId ?: continue
            val spec = matById[matId]
            val code = spec?.csvCode ?: matId
            val name = when {
                spec == null -> matId
                labels.useChineseMaterialNames -> spec.nameZh
                else -> spec.nameEn
            }
            val stamp = cell.stampId?.let { stampById[it] }
            val stampSymbol = stamp?.symbol ?: cell.stampId.orEmpty()
            val armsText = stamp?.let { formatStampArms(it.mask, labels) }.orEmpty()
            sb.append(cell.row + 1).append(',')
                .append(cell.col + 1).append(',')
                .append(csvEscape(code)).append(',')
                .append(csvEscape(name)).append(',')
                .append(csvEscape(stampSymbol)).append(',')
                .append(csvEscape(armsText)).append('\n')
        }
        return sb.toString()
    }

    private fun exportMatrix2dCsv(
        snapshot: TileArtGridSnapshot,
        matById: Map<String, RoadMaterialSpec>,
        stampById: Map<String, RoadStampSpec>,
    ): String {
        val w = snapshot.width.coerceAtLeast(1)
        val h = snapshot.height.coerceAtLeast(1)
        val grid = Array(h) { arrayOfNulls<MatchedGridCell>(w) }
        for (cell in snapshot.cells) {
            if (!cell.locked && cell.row in 0 until h && cell.col in 0 until w && !cell.materialId.isNullOrBlank()) {
                grid[cell.row][cell.col] = cell
            }
        }
        val sb = StringBuilder(w * h * 4)
        for (r in 0 until h) {
            for (c in 0 until w) {
                if (c > 0) sb.append(',')
                val cell = grid[r][c]
                if (cell == null) {
                    sb.append('.')
                } else {
                    val matId = cell.materialId!!
                    val code = matById[matId]?.csvCode ?: matId
                    val stamp = cell.stampId?.let { stampById[it] }
                    if (stamp != null) {
                        sb.append(code).append(':').append(stamp.id)
                    } else {
                        sb.append(code)
                    }
                }
            }
            sb.append('\n')
        }
        return sb.toString()
    }

    fun exportPlanPng(
        result: PaletteMatchResult,
        options: TileArtPngOptions = TileArtPngOptions(),
        catalog: List<RoadMaterialSpec> = BlueprintMaterialCatalog.builtInMaterials,
        stamps: List<RoadStampSpec> = BlueprintMaterialCatalog.builtInStamps,
    ): TileArtPngArtifact = exportPlanPng(fromMatchResult(result), options, catalog, stamps)

    fun exportPlanPng(
        document: BlueprintDocument,
        options: TileArtPngOptions = TileArtPngOptions(),
        catalog: List<RoadMaterialSpec> = BlueprintMaterialCatalog.builtInMaterials,
        stamps: List<RoadStampSpec> = BlueprintMaterialCatalog.builtInStamps,
    ): TileArtPngArtifact = exportPlanPng(fromDocument(document), options, catalog, stamps)

    fun exportPlanPng(
        snapshot: TileArtGridSnapshot,
        options: TileArtPngOptions = TileArtPngOptions(),
        catalog: List<RoadMaterialSpec> = BlueprintMaterialCatalog.builtInMaterials,
        stamps: List<RoadStampSpec> = BlueprintMaterialCatalog.builtInStamps,
    ): TileArtPngArtifact {
        val rendered = renderRgbBuffer(snapshot, options, catalog, stamps)
        val pngBytes = encodeRgbPng(rendered.widthPx, rendered.heightPx, rendered.rgbPixels)
        return TileArtPngArtifact(
            widthPx = rendered.widthPx,
            heightPx = rendered.heightPx,
            cellPx = rendered.cellPx,
            gridWidth = rendered.gridWidth,
            gridHeight = rendered.gridHeight,
            highlightedMaterialIds = options.highlightedMaterialIds,
            pngBytes = pngBytes,
        )
    }

    /** 将网格渲染为纯 JVM RGB 像素缓冲（支持施工图坐标/图例与多选材质高亮）。 */
    fun renderRgbBuffer(
        snapshot: TileArtGridSnapshot,
        options: TileArtPngOptions = TileArtPngOptions(),
        catalog: List<RoadMaterialSpec> = BlueprintMaterialCatalog.builtInMaterials,
        stamps: List<RoadStampSpec> = BlueprintMaterialCatalog.builtInStamps,
    ): RenderedTileArtImage {
        val gw = snapshot.width.coerceIn(1, BlueprintPaletteMatcher.MAX_CANVAS_SIDE)
        val gh = snapshot.height.coerceIn(1, BlueprintPaletteMatcher.MAX_CANVAS_SIDE)
        val matById = catalog.associateBy { it.id }
        val stampById = stamps.associateBy { it.id }

        val cellPx = chooseAdaptiveCellPx(gw, gh, options.requestedCellPx, options.mode)
        val sortedLegend = snapshot.materialCounts.entries
            .filter { it.value > 0 }
            .sortedWith(compareByDescending<Map.Entry<String, Int>> { it.value }.thenBy { it.key })

        val isPlan = options.mode == TileArtRenderMode.CONSTRUCTION_PLAN
        val headerH = if (isPlan) 36 else 8
        val leftRulerW = if (isPlan) 38 else 8
        val topRulerH = if (isPlan) 22 else 8
        val rightPad = if (isPlan) 20 else 8
        val bottomPad = if (isPlan) 16 else 8

        val gridPixelW = gw * cellPx
        val gridPixelH = gh * cellPx
        val minSheetW = if (isPlan) 420 else (gridPixelW + leftRulerW + rightPad)
        val contentW = max(minSheetW, leftRulerW + gridPixelW + rightPad)

        val legendCols = if (isPlan && sortedLegend.isNotEmpty()) {
            max(1, (contentW - 24) / 140).coerceAtMost(8)
        } else {
            1
        }
        val legendRows = if (isPlan && sortedLegend.isNotEmpty()) {
            ceil(sortedLegend.size.toDouble() / legendCols.toDouble()).toInt()
        } else {
            0
        }
        val legendRowH = 26
        val legendTopGap = if (legendRows > 0) 16 else 0
        val legendSectionH = if (legendRows > 0) legendTopGap + 18 + legendRows * legendRowH + 8 else 0

        val totalW = contentW.coerceAtMost(MAX_EXPORT_DIMENSION_PX)
        val rawTotalH = headerH + topRulerH + gridPixelH + legendSectionH + bottomPad
        val maxHByPixels = (MAX_EXPORT_PIXELS / totalW.coerceAtLeast(1)).coerceAtLeast(headerH + topRulerH + gridPixelH + bottomPad)
        val totalH = min(rawTotalH, maxHByPixels).coerceAtMost(MAX_EXPORT_DIMENSION_PX)

        val buf = RgbCanvas(totalW, totalH, COLOR_SHEET_BG)
        val gridOriginX = leftRulerW + ((totalW - leftRulerW - rightPad - gridPixelW) / 2).coerceAtLeast(0)
        val gridOriginY = headerH + topRulerH

        // 1. 顶部施工图元信息栏
        if (isPlan) {
            val totalTiles = snapshot.materialCounts.values.sum()
            val cleanTitle = sanitizeAsciiHeader(options.title).ifEmpty { "TILE ART" }
            val filterPart = if (options.highlightedMaterialIds.isNotEmpty()) {
                " | HL:${options.highlightedMaterialIds.size}"
            } else {
                ""
            }
            val stampPart = if (snapshot.stampCount > 0) " | ST:${snapshot.stampCount}" else ""
            val headerLine = "$cleanTitle  ${gw}X${gh} | TILES:$totalTiles | MATS:${sortedLegend.size}$stampPart$filterPart"
            buf.drawText(14, 12, headerLine, COLOR_TEXT_PRIMARY, scale = if (totalW >= 640) 2 else 1)
        }

        // 2. 草地底色与每个铺装单元格
        buf.fillRect(gridOriginX, gridOriginY, gridPixelW, gridPixelH, COLOR_CANVAS_GRASS)
        val hlSet = options.highlightedMaterialIds
        val hasFilter = hlSet.isNotEmpty()

        for (cell in snapshot.cells) {
            if (cell.locked || cell.col !in 0 until gw || cell.row !in 0 until gh) continue
            val matId = cell.materialId ?: continue
            val spec = matById[matId]
            val rawRgb = when {
                spec == null -> 0x9E9E9E
                options.daylightPreview -> spec.previewArgb() and 0x00FFFFFF
                else -> spec.matchArgb() and 0x00FFFFFF
            }
            val isHighlighted = !hasFilter || (matId in hlSet)
            val fillRgb = if (isHighlighted) rawRgb else blendRgb(rawRgb, COLOR_DIM_TARGET, 0.22)
            val x0 = gridOriginX + cell.col * cellPx
            val y0 = gridOriginY + cell.row * cellPx
            buf.fillRect(x0, y0, cellPx, cellPx, fillRgb)

            if (options.showStamps) {
                val stamp = cell.stampId?.let { stampById[it] }
                if (stamp != null && cellPx >= 6) {
                    val ink = if (isHighlighted) COLOR_STAMP_INK else blendRgb(COLOR_STAMP_INK, COLOR_DIM_TARGET, 0.28)
                    drawStamp(buf, x0, y0, cellPx, stamp, ink)
                }
            }

            if (hasFilter && isHighlighted && cellPx >= 6) {
                val borderColor = if (luminance(fillRgb) > 155.0) COLOR_HIGHLIGHT_ACCENT else 0xFFFFFF
                buf.strokeRect(x0, y0, cellPx, cellPx, borderColor, thickness = if (cellPx >= 18) 2 else 1)
            }

            if (isPlan && options.showCellCodes && cellPx >= 14 && (!hasFilter || isHighlighted)) {
                val code = spec?.csvCode ?: "?"
                val textColor = if (luminance(fillRgb) > 142.0) 0x111827 else 0xFFFFFF
                val textW = measureTextWidth(code, scale = 1)
                val tx = x0 + (cellPx - textW) / 2
                val ty = y0 + (cellPx - 7) / 2
                buf.drawText(tx, ty, code, textColor, scale = 1)
            }
        }

        // 3. 格线（常规 1px 细线 + 5 格/10 格加粗标尺线，方便大画布对齐施工）
        if (options.showGridLines) {
            if (cellPx >= 6) {
                for (c in 1 until gw) {
                    val x = gridOriginX + c * cellPx
                    val color = when {
                        c % 10 == 0 -> COLOR_GRID_MAJOR_10
                        c % 5 == 0 -> COLOR_GRID_MAJOR_5
                        else -> COLOR_GRID_MINOR
                    }
                    buf.drawVLine(x, gridOriginY, gridOriginY + gridPixelH - 1, color)
                    if (c % 10 == 0 && cellPx >= 12 && x + 1 < gridOriginX + gridPixelW) {
                        buf.drawVLine(x + 1, gridOriginY, gridOriginY + gridPixelH - 1, color)
                    }
                }
                for (r in 1 until gh) {
                    val y = gridOriginY + r * cellPx
                    val color = when {
                        r % 10 == 0 -> COLOR_GRID_MAJOR_10
                        r % 5 == 0 -> COLOR_GRID_MAJOR_5
                        else -> COLOR_GRID_MINOR
                    }
                    buf.drawHLine(gridOriginX, gridOriginX + gridPixelW - 1, y, color)
                    if (r % 10 == 0 && cellPx >= 12 && y + 1 < gridOriginY + gridPixelH) {
                        buf.drawHLine(gridOriginX, gridOriginX + gridPixelW - 1, y + 1, color)
                    }
                }
            } else {
                for (c in 5 until gw step 5) {
                    val x = gridOriginX + c * cellPx
                    val color = if (c % 10 == 0) COLOR_GRID_MAJOR_10 else COLOR_GRID_MAJOR_5
                    buf.drawVLine(x, gridOriginY, gridOriginY + gridPixelH - 1, color)
                }
                for (r in 5 until gh step 5) {
                    val y = gridOriginY + r * cellPx
                    val color = if (r % 10 == 0) COLOR_GRID_MAJOR_10 else COLOR_GRID_MAJOR_5
                    buf.drawHLine(gridOriginX, gridOriginX + gridPixelW - 1, y, color)
                }
            }
        }
        buf.strokeRect(gridOriginX, gridOriginY, gridPixelW, gridPixelH, COLOR_BORDER, thickness = 2)

        // 4. 1 基行列坐标轴标尺
        if (isPlan) {
            val labelStep = when {
                cellPx >= 22 -> 1
                cellPx >= 14 -> 5
                else -> 10
            }
            for (c in 0 until gw) {
                val num = c + 1
                if (num == 1 || num == gw || num % labelStep == 0) {
                    val label = num.toString()
                    val lw = measureTextWidth(label, scale = 1)
                    val cx = gridOriginX + c * cellPx + (cellPx - lw) / 2
                    buf.drawText(cx, gridOriginY - 12, label, COLOR_TEXT_MUTED, scale = 1)
                }
            }
            for (r in 0 until gh) {
                val num = r + 1
                if (num == 1 || num == gh || num % labelStep == 0) {
                    val label = num.toString()
                    val lw = measureTextWidth(label, scale = 1)
                    val rx = (gridOriginX - 6 - lw).coerceAtLeast(2)
                    val ry = gridOriginY + r * cellPx + (cellPx - 7) / 2
                    buf.drawText(rx, ry, label, COLOR_TEXT_MUTED, scale = 1)
                }
            }
        }

        // 5. 底部色卡图例（材质编号 + 色块 + 数量 + 高亮标记）
        if (isPlan && sortedLegend.isNotEmpty()) {
            val legendStartY = gridOriginY + gridPixelH + legendTopGap
            if (legendStartY + 24 < totalH) {
                buf.drawText(14, legendStartY, "LEGEND (CODE / COUNT)", COLOR_TEXT_MUTED, scale = 1)
                val cardStartY = legendStartY + 14
                val cardGap = 6
                val usableW = (totalW - 28).coerceAtLeast(120)
                val cardW = ((usableW - (legendCols - 1) * cardGap) / legendCols).coerceAtLeast(100)
                for ((idx, entry) in sortedLegend.withIndex()) {
                    val colIdx = idx % legendCols
                    val rowIdx = idx / legendCols
                    val cx = 14 + colIdx * (cardW + cardGap)
                    val cy = cardStartY + rowIdx * legendRowH
                    if (cy + 22 >= totalH) break
                    val matId = entry.key
                    val count = entry.value
                    val spec = matById[matId]
                    val swatchRgb = when {
                        spec == null -> 0x9E9E9E
                        options.daylightPreview -> spec.previewArgb() and 0x00FFFFFF
                        else -> spec.matchArgb() and 0x00FFFFFF
                    }
                    val selected = matId in hlSet
                    buf.fillRect(cx, cy, cardW, 22, COLOR_LEGEND_CARD_BG)
                    buf.strokeRect(
                        cx,
                        cy,
                        cardW,
                        22,
                        if (selected) COLOR_HIGHLIGHT_ACCENT else COLOR_LEGEND_CARD_BORDER,
                        thickness = if (selected) 2 else 1,
                    )
                    buf.fillRect(cx + 4, cy + 4, 14, 14, swatchRgb)
                    buf.strokeRect(cx + 4, cy + 4, 14, 14, COLOR_BORDER, thickness = 1)
                    val code = spec?.csvCode ?: "?"
                    val idxText = spec?.let { String.format(Locale.ROOT, "#%02d", it.index) } ?: "#--"
                    val hlMark = if (selected) "*" else ""
                    val label = "$code $idxText X$count$hlMark"
                    buf.drawText(cx + 22, cy + 8, label, COLOR_TEXT_PRIMARY, scale = 1)
                }
            }
        }

        return RenderedTileArtImage(
            widthPx = totalW,
            heightPx = totalH,
            cellPx = cellPx,
            gridWidth = gw,
            gridHeight = gh,
            gridOriginX = gridOriginX,
            gridOriginY = gridOriginY,
            rgbPixels = buf.pixels,
        )
    }

    /** 纯 JVM RFC-2083 24 位 RGB PNG 编码器（零 Android Bitmap 依赖，自动释放 Deflater）。 */
    fun encodeRgbPng(width: Int, height: Int, rgbPixels: IntArray): ByteArray {
        require(width > 0 && height > 0 && rgbPixels.size >= width * height) {
            "Invalid RGB buffer for PNG encode: ${width}x${height}, len=${rgbPixels.size}"
        }
        val rowStride = 1 + width * 3
        val raw = ByteArray(rowStride * height)
        for (y in 0 until height) {
            val dstRow = y * rowStride
            raw[dstRow] = 0 // PNG filter 0 (None)
            val srcRow = y * width
            var dst = dstRow + 1
            for (x in 0 until width) {
                val rgb = rgbPixels[srcRow + x]
                raw[dst++] = ((rgb ushr 16) and 0xFF).toByte()
                raw[dst++] = ((rgb ushr 8) and 0xFF).toByte()
                raw[dst++] = (rgb and 0xFF).toByte()
            }
        }

        val compressed = ByteArrayOutputStream(max(1024, raw.size / 6))
        val deflater = Deflater(Deflater.DEFAULT_COMPRESSION)
        try {
            deflater.setInput(raw)
            deflater.finish()
            val chunk = ByteArray(16_384)
            while (!deflater.finished()) {
                val n = deflater.deflate(chunk)
                if (n > 0) compressed.write(chunk, 0, n)
            }
        } finally {
            deflater.end()
        }

        val out = ByteArrayOutputStream(compressed.size() + 64)
        DataOutputStream(out).use { dos ->
            dos.write(PNG_SIGNATURE)
            val ihdr = ByteArrayOutputStream(13).also { b ->
                DataOutputStream(b).apply {
                    writeInt(width)
                    writeInt(height)
                    writeByte(8) // bit depth
                    writeByte(2) // color type: Truecolor RGB
                    writeByte(0) // compression method
                    writeByte(0) // filter method
                    writeByte(0) // interlace: none
                }
            }.toByteArray()
            writePngChunk(dos, "IHDR", ihdr)
            writePngChunk(dos, "IDAT", compressed.toByteArray())
            writePngChunk(dos, "IEND", ByteArray(0))
        }
        return out.toByteArray()
    }

    private val PNG_SIGNATURE = byteArrayOf(
        0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
    )

    private fun writePngChunk(dos: DataOutputStream, type: String, payload: ByteArray) {
        val typeBytes = type.toByteArray(Charsets.US_ASCII)
        dos.writeInt(payload.size)
        dos.write(typeBytes)
        dos.write(payload)
        val crc = CRC32()
        crc.update(typeBytes)
        crc.update(payload)
        dos.writeInt(crc.value.toInt())
    }

    private fun formatStampArms(mask: Int, labels: TileArtCsvLabels): String {
        val sb = StringBuilder(4)
        if ((mask and 1) != 0) sb.append(labels.armNorth)
        if ((mask and 2) != 0) sb.append(labels.armEast)
        if ((mask and 4) != 0) sb.append(labels.armSouth)
        if ((mask and 8) != 0) sb.append(labels.armWest)
        return sb.toString()
    }

    private fun csvEscape(raw: String): String {
        val needsQuote = raw.any { it == ',' || it == '"' || it == '\n' || it == '\r' }
        if (!needsQuote) return raw
        return "\"" + raw.replace("\"", "\"\"") + "\""
    }

    private fun sanitizeAsciiHeader(raw: String): String {
        if (raw.isBlank()) return ""
        val sb = StringBuilder(min(raw.length, 24))
        for (ch in raw.trim().uppercase(Locale.ROOT)) {
            if (sb.length >= 24) break
            if (ch in 'A'..'Z' || ch in '0'..'9' || ch == '_' || ch == '-' || ch == ' ') {
                sb.append(ch)
            }
        }
        return sb.toString().trim()
    }

    private fun blendRgb(fg: Int, bg: Int, fgWeight: Double): Int {
        val w = fgWeight.coerceIn(0.0, 1.0)
        val inv = 1.0 - w
        val r = (((fg ushr 16) and 0xFF) * w + ((bg ushr 16) and 0xFF) * inv).roundToInt().coerceIn(0, 255)
        val g = (((fg ushr 8) and 0xFF) * w + ((bg ushr 8) and 0xFF) * inv).roundToInt().coerceIn(0, 255)
        val b = ((fg and 0xFF) * w + (bg and 0xFF) * inv).roundToInt().coerceIn(0, 255)
        return (r shl 16) or (g shl 8) or b
    }

    private fun luminance(rgb: Int): Double {
        val r = (rgb ushr 16) and 0xFF
        val g = (rgb ushr 8) and 0xFF
        val b = rgb and 0xFF
        return 0.299 * r + 0.587 * g + 0.114 * b
    }

    private fun drawStamp(
        buf: RgbCanvas,
        x0: Int,
        y0: Int,
        cellPx: Int,
        stamp: RoadStampSpec,
        color: Int,
    ) {
        val radius = max(1, (cellPx * 0.11).roundToInt())
        val cx = x0 + cellPx / 2
        val cy = y0 + cellPx / 2
        val hasN = (stamp.mask and 1) != 0
        val hasE = (stamp.mask and 2) != 0
        val hasS = (stamp.mask and 4) != 0
        val hasW = (stamp.mask and 8) != 0

        if (stamp.type == "arc") {
            val p1x = cx.toDouble()
            val p1y = when {
                hasN -> y0.toDouble()
                hasS -> (y0 + cellPx - 1).toDouble()
                else -> cy.toDouble()
            }
            val p2x = when {
                hasE -> (x0 + cellPx - 1).toDouble()
                hasW -> x0.toDouble()
                else -> cx.toDouble()
            }
            val p2y = cy.toDouble()
            val steps = max(8, cellPx)
            var prevX = p1x.roundToInt()
            var prevY = p1y.roundToInt()
            for (i in 1..steps) {
                val t = i.toDouble() / steps.toDouble()
                val mt = 1.0 - t
                val qx = (mt * mt * p1x + 2.0 * mt * t * cx + t * t * p2x).roundToInt()
                val qy = (mt * mt * p1y + 2.0 * mt * t * cy + t * t * p2y).roundToInt()
                buf.drawThickLine(prevX, prevY, qx, qy, radius, color)
                prevX = qx
                prevY = qy
            }
        } else {
            if (hasN) buf.drawThickLine(cx, cy, cx, y0, radius, color)
            if (hasE) buf.drawThickLine(cx, cy, x0 + cellPx - 1, cy, radius, color)
            if (hasS) buf.drawThickLine(cx, cy, cx, y0 + cellPx - 1, radius, color)
            if (hasW) buf.drawThickLine(cx, cy, x0, cy, radius, color)
        }
    }

    private fun measureTextWidth(text: String, scale: Int): Int {
        if (text.isEmpty()) return 0
        return (text.length * 6 - 1) * scale
    }

    /** 轻量像素画布（支持矩形、粗线与 5×7 点阵 ASCII 字符）。 */
    private class RgbCanvas(
        val width: Int,
        val height: Int,
        bgColor: Int,
    ) {
        val pixels: IntArray = IntArray(width * height) { bgColor }

        fun setPixel(x: Int, y: Int, rgb: Int) {
            if (x in 0 until width && y in 0 until height) {
                pixels[y * width + x] = rgb
            }
        }

        fun fillRect(x: Int, y: Int, w: Int, h: Int, rgb: Int) {
            val x0 = max(0, x)
            val y0 = max(0, y)
            val x1 = min(width, x + w)
            val y1 = min(height, y + h)
            if (x0 >= x1 || y0 >= y1) return
            for (yy in y0 until y1) {
                val base = yy * width
                for (xx in x0 until x1) {
                    pixels[base + xx] = rgb
                }
            }
        }

        fun drawHLine(x0: Int, x1: Int, y: Int, rgb: Int) {
            if (y !in 0 until height) return
            val s = max(0, min(x0, x1))
            val e = min(width - 1, max(x0, x1))
            val base = y * width
            for (x in s..e) {
                pixels[base + x] = rgb
            }
        }

        fun drawVLine(x: Int, y0: Int, y1: Int, rgb: Int) {
            if (x !in 0 until width) return
            val s = max(0, min(y0, y1))
            val e = min(height - 1, max(y0, y1))
            for (y in s..e) {
                pixels[y * width + x] = rgb
            }
        }

        fun strokeRect(x: Int, y: Int, w: Int, h: Int, rgb: Int, thickness: Int = 1) {
            val t = thickness.coerceAtLeast(1)
            fillRect(x, y, w, t, rgb)
            fillRect(x, y + h - t, w, t, rgb)
            fillRect(x, y, t, h, rgb)
            fillRect(x + w - t, y, t, h, rgb)
        }

        fun drawThickLine(x0: Int, y0: Int, x1: Int, y1: Int, radius: Int, rgb: Int) {
            var cx = x0
            var cy = y0
            val dx = abs(x1 - x0)
            val dy = abs(y1 - y0)
            val sx = if (x0 < x1) 1 else -1
            val sy = if (y0 < y1) 1 else -1
            var err = dx - dy
            while (true) {
                fillRect(cx - radius, cy - radius, radius * 2 + 1, radius * 2 + 1, rgb)
                if (cx == x1 && cy == y1) break
                val e2 = err * 2
                if (e2 > -dy) {
                    err -= dy
                    cx += sx
                }
                if (e2 < dx) {
                    err += dx
                    cy += sy
                }
            }
        }

        fun drawText(x: Int, y: Int, text: String, rgb: Int, scale: Int = 1) {
            var cursorX = x
            val s = scale.coerceAtLeast(1)
            for (rawCh in text) {
                val ch = rawCh.uppercaseChar()
                val glyph = FONT_5X7[ch] ?: FONT_5X7[' ']!!
                for (row in 0 until 7) {
                    val bits = glyph[row]
                    for (col in 0 until 5) {
                        if ((bits and (1 shl (4 - col))) != 0) {
                            fillRect(cursorX + col * s, y + row * s, s, s, rgb)
                        }
                    }
                }
                cursorX += 6 * s
            }
        }
    }

    private val FONT_5X7: Map<Char, IntArray> = mapOf(
        ' ' to intArrayOf(0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00),
        '0' to intArrayOf(0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E),
        '1' to intArrayOf(0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E),
        '2' to intArrayOf(0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F),
        '3' to intArrayOf(0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E),
        '4' to intArrayOf(0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02),
        '5' to intArrayOf(0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E),
        '6' to intArrayOf(0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E),
        '7' to intArrayOf(0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08),
        '8' to intArrayOf(0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E),
        '9' to intArrayOf(0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C),
        'A' to intArrayOf(0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11),
        'B' to intArrayOf(0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E),
        'C' to intArrayOf(0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E),
        'D' to intArrayOf(0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C),
        'E' to intArrayOf(0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F),
        'F' to intArrayOf(0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10),
        'G' to intArrayOf(0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F),
        'H' to intArrayOf(0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11),
        'I' to intArrayOf(0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E),
        'J' to intArrayOf(0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0C),
        'K' to intArrayOf(0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11),
        'L' to intArrayOf(0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F),
        'M' to intArrayOf(0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11),
        'N' to intArrayOf(0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11),
        'O' to intArrayOf(0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E),
        'P' to intArrayOf(0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10),
        'Q' to intArrayOf(0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D),
        'R' to intArrayOf(0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11),
        'S' to intArrayOf(0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E),
        'T' to intArrayOf(0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04),
        'U' to intArrayOf(0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E),
        'V' to intArrayOf(0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04),
        'W' to intArrayOf(0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11),
        'X' to intArrayOf(0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11),
        'Y' to intArrayOf(0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04),
        'Z' to intArrayOf(0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F),
        '-' to intArrayOf(0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00),
        '_' to intArrayOf(0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F),
        ':' to intArrayOf(0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00),
        '|' to intArrayOf(0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04),
        '/' to intArrayOf(0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10),
        '#' to intArrayOf(0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A),
        '(' to intArrayOf(0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02),
        ')' to intArrayOf(0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08),
        '*' to intArrayOf(0x00, 0x15, 0x0E, 0x1F, 0x0E, 0x15, 0x00),
        '.' to intArrayOf(0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C),
        '?' to intArrayOf(0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04),
    )
}
