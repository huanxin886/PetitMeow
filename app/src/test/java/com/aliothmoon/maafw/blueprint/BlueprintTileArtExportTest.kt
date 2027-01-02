package com.aliothmoon.maafw.blueprint

import java.io.ByteArrayInputStream
import javax.imageio.ImageIO
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

class BlueprintTileArtExportTest {

    @Test
    fun `computeLockedDimensions preserves aspect ratio up to 160 and reports clamp overflow`() {
        // 16:9 横图：锁定宽 160 -> 高 90（未截断）
        val landscape = BlueprintPaletteMatcher.computeLockedDimensions(
            srcWidth = 1600,
            srcHeight = 900,
            editedValue = 160,
            editedAxis = LockedDimensionAxis.WIDTH,
        )
        assertEquals(160, landscape.width)
        assertEquals(90, landscape.height)
        assertFalse(landscape.clamped)
        assertFalse(landscape.overflow)

        // 9:16 竖图：锁定高 120 -> 宽 68
        val portrait = BlueprintPaletteMatcher.computeLockedDimensions(
            srcWidth = 900,
            srcHeight = 1600,
            editedValue = 120,
            editedAxis = LockedDimensionAxis.HEIGHT,
        )
        assertEquals(68, portrait.width)
        assertEquals(120, portrait.height)
        assertFalse(portrait.clamped)

        // 极端细长图 100x800，编辑宽 80 -> 理论高 640，按 160 上限夹紧并标注 overflow=true
        val extreme = BlueprintPaletteMatcher.computeLockedDimensions(
            srcWidth = 100,
            srcHeight = 800,
            editedValue = 80,
            editedAxis = LockedDimensionAxis.WIDTH,
        )
        assertEquals(80, extreme.width)
        assertEquals(160, extreme.height)
        assertTrue(extreme.clamped)
        assertTrue(extreme.overflow)
        assertEquals(640, extreme.rawComputed)

        // 常用预设 160 对 400x1600 竖图按长边缩放到 40x160，避免拉伸
        val presetFit = BlueprintPaletteMatcher.computeLockedDimensionsForPreset(
            srcWidth = 400,
            srcHeight = 1600,
            presetMaxEdge = 160,
        )
        assertEquals(40, presetFit.width)
        assertEquals(160, presetFit.height)
        assertFalse(presetFit.clamped)

        // 预设清单完整包含 12/20/32/48/80/120/160
        assertEquals(listOf(12, 20, 32, 48, 80, 120, 160), BlueprintPaletteMatcher.CANVAS_SIZE_PRESETS)
    }

    @Test
    fun `matcher handles full 160x160 canvas accurately with optimal 3x3 packing and valid blueprint`() {
        val w = 160
        val h = 160
        // 四象限纯色：左上柏油(#514646)、右上度假海浪(#37babb)、左下原始沙土(#f1a34e)、右下绿色棋格(#80c1aa)
        val pixels = IntArray(w * h) { idx ->
            val col = idx % w
            val row = idx / w
            when {
                row < 80 && col < 80 -> 0xFF514646.toInt()
                row < 80 && col >= 80 -> 0xFF37BABB.toInt()
                row >= 80 && col < 80 -> 0xFFF1A34E.toInt()
                else -> 0xFF80C1AA.toInt()
            }
        }
        val res = BlueprintPaletteMatcher.matchArgbImage(
            srcWidth = w,
            srcHeight = h,
            argbPixels = pixels,
            config = PaletteMatchConfig(
                targetWidth = w,
                targetHeight = h,
                anchorGx = 400,
                anchorGz = 300,
                metric = PaletteDistanceMetric.CIELAB_DE2000,
                pack3x3 = true,
            ),
        )
        assertEquals(160, res.width)
        assertEquals(160, res.height)
        assertEquals(25_600, res.cells.size)
        assertEquals(6400, res.materialCounts["tile-26-urban-asphalt"])
        assertEquals(6400, res.materialCounts["tile-22-resort-wave"])
        assertEquals(6400, res.materialCounts["tile-01-raw-sand"])
        assertEquals(6400, res.materialCounts["tile-09-green-checker"])
        // 每块 80x80 最多可装 floor(80/3)^2 = 26 * 26 = 676 个 3x3，4 象限共 2704 个 3x3
        assertEquals(2704, res.packed3x3Count)
        assertEquals(25_600 - 2704 * 9, res.packed1x1Count)
        val validation = BlueprintValidator.validate(res.document)
        assertTrue("160x160 document must pass BlueprintValidator: $validation", validation.valid)
    }

    @Test
    fun `csv export supports both PC row-list and matrix-2d formats and roundtrips losslessly`() {
        val cells = listOf(
            MatchedGridCell(col = 0, row = 0, gx = 400, gz = 200, materialId = "tile-00-wild-sand", stampId = null),
            MatchedGridCell(col = 1, row = 0, gx = 401, gz = 200, materialId = "tile-01-raw-sand", stampId = "line_h"),
            MatchedGridCell(col = 0, row = 1, gx = 400, gz = 199, materialId = "tile-26-urban-asphalt", stampId = "cross"),
            MatchedGridCell(col = 1, row = 1, gx = 401, gz = 199, materialId = null, stampId = null),
        )
        val matched = BlueprintPaletteMatcher.compileMatchedGrid(
            width = 2,
            height = 2,
            anchorGx = 400,
            anchorGz = 200,
            buildLevel = 1,
            cells = cells,
            blueprintId = "export_roundtrip",
            islandType = "default_island",
            pack3x3 = true,
        )

        val rowListCsv = TileArtExporter.exportCsv(matched, format = TileArtCsvFormat.ROW_LIST)
        val lines = rowListCsv.trim().lines()
        assertEquals(4, lines.size) // 1 header + 3 filled tiles
        assertTrue(lines[0].startsWith("row,col,code,material,stamp,arms"))
        assertTrue(lines[2].contains(",B,"))
        assertTrue(lines[2].contains(",─,EW"))
        assertTrue(lines[3].contains(",AA,"))
        assertTrue(lines[3].contains(",┼,NESW"))

        // 回导校验：ROW_LIST 无损还原材质与印花
        val reimportedRow = BlueprintPaletteMatcher.importRoadPlanOrCsv(rowListCsv).getOrThrow()
        assertEquals(1, reimportedRow.materialCounts["tile-00-wild-sand"])
        assertEquals(1, reimportedRow.materialCounts["tile-01-raw-sand"])
        assertEquals(1, reimportedRow.materialCounts["tile-26-urban-asphalt"])
        assertEquals(2, reimportedRow.stampCount)
        assertTrue(reimportedRow.document.targets.any { it.set.materialId == "tile-01-raw-sand" && it.set.stampId == "line_h" })
        assertTrue(reimportedRow.document.targets.any { it.set.materialId == "tile-26-urban-asphalt" && it.set.stampId == "cross" })

        // 紧凑 2D 矩阵 CSV 同样支持空位 `.` 与 `编号:印花` 双向互通
        val matrixCsv = TileArtExporter.exportCsv(matched.document, format = TileArtCsvFormat.MATRIX_2D)
        val matrixLines = matrixCsv.trim().lines()
        assertEquals(listOf("A,B:line_h", "AA:cross,."), matrixLines)
        val reimportedMatrix = BlueprintPaletteMatcher.importRoadPlanOrCsv(matrixCsv).getOrThrow()
        assertEquals(3, reimportedMatrix.materialCounts.values.sum())
        assertEquals(2, reimportedMatrix.stampCount)
    }

    @Test
    fun `plan PNG renders valid image with multi-material highlight dimming and 160x160 memory safety`() {
        val matA = BlueprintMaterialCatalog.findById("tile-16-rhombus-flower")!! // red
        val matB = BlueprintMaterialCatalog.findById("tile-22-resort-wave")!!    // cyan
        val matC = BlueprintMaterialCatalog.findById("tile-26-urban-asphalt")!!  // dark
        val cells = listOf(
            MatchedGridCell(col = 0, row = 0, gx = 400, gz = 200, materialId = matA.id, stampId = null),
            MatchedGridCell(col = 1, row = 0, gx = 401, gz = 200, materialId = matB.id, stampId = null),
            MatchedGridCell(col = 2, row = 0, gx = 402, gz = 200, materialId = matC.id, stampId = "line_v"),
        )
        val snap = TileArtGridSnapshot(
            width = 3,
            height = 1,
            cells = cells,
            materialCounts = mapOf(matA.id to 1, matB.id to 1, matC.id to 1),
            stampCount = 1,
        )

        // 多选高亮 {matA, matC}，非选中的 matB 必须显著降亮趋近浅灰背景
        val highlighted = setOf(matA.id, matC.id)
        val rendered = TileArtExporter.renderRgbBuffer(
            snapshot = snap,
            options = TileArtPngOptions(
                mode = TileArtRenderMode.CONSTRUCTION_PLAN,
                daylightPreview = false,
                highlightedMaterialIds = highlighted,
                showCellCodes = false,
                showStamps = false,
                requestedCellPx = 24,
                title = "MULTI HL TEST",
            ),
        )
        val cellA = rendered.rgbPixels[(rendered.gridOriginY + 12) * rendered.widthPx + (rendered.gridOriginX + 12)]
        val cellB = rendered.rgbPixels[(rendered.gridOriginY + 12) * rendered.widthPx + (rendered.gridOriginX + 24 + 12)]
        val cellC = rendered.rgbPixels[(rendered.gridOriginY + 12) * rendered.widthPx + (rendered.gridOriginX + 48 + 12)]
        assertEquals(matA.matchArgb() and 0x00FFFFFF, cellA)
        assertEquals(matC.matchArgb() and 0x00FFFFFF, cellC)
        assertFalse("Unselected material B must be dimmed", cellB == (matB.matchArgb() and 0x00FFFFFF))
        // matB 原色红通道较低(55)，与 0xEEF0F2 按 0.22 混合后红通道显著抬高 (> 180)
        val dimmedRedB = (cellB ushr 16) and 0xFF
        assertTrue("Expected dimmed B red channel > 180, got $dimmedRedB", dimmedRedB > 180)

        // 编码为标准 PNG 并用 JVM ImageIO 完整解码校验
        val artifact = TileArtExporter.exportPlanPng(
            snapshot = snap,
            options = TileArtPngOptions(
                mode = TileArtRenderMode.CONSTRUCTION_PLAN,
                highlightedMaterialIds = highlighted,
                title = "PLAN PNG",
            ),
        )
        assertTrue(artifact.pngBytes.size > 128)
        assertEquals(0x89.toByte(), artifact.pngBytes[0])
        assertEquals('P'.code.toByte(), artifact.pngBytes[1])
        assertEquals('N'.code.toByte(), artifact.pngBytes[2])
        assertEquals('G'.code.toByte(), artifact.pngBytes[3])
        val decoded = ImageIO.read(ByteArrayInputStream(artifact.pngBytes))
        assertNotNull("ImageIO must decode exported PNG cleanly", decoded)
        assertEquals(artifact.widthPx, decoded.width)
        assertEquals(artifact.heightPx, decoded.height)

        // 160x160 大画布施工图导出安全受限于 MAX_EXPORT_DIMENSION_PX 且可正常解码
        val largeCells = ArrayList<MatchedGridCell>(160 * 160)
        for (r in 0 until 160) {
            for (c in 0 until 160) {
                val id = if ((r + c) % 2 == 0) matA.id else matB.id
                largeCells += MatchedGridCell(c, r, 400 + c, 360 - r, id)
            }
        }
        val largeSnap = TileArtGridSnapshot(
            width = 160,
            height = 160,
            cells = largeCells,
            materialCounts = mapOf(matA.id to 12_800, matB.id to 12_800),
            stampCount = 0,
        )
        val largePng = TileArtExporter.exportPlanPng(largeSnap)
        assertTrue(largePng.widthPx <= TileArtExporter.MAX_EXPORT_DIMENSION_PX)
        assertTrue(largePng.heightPx <= TileArtExporter.MAX_EXPORT_DIMENSION_PX)
        assertTrue(largePng.widthPx.toLong() * largePng.heightPx.toLong() <= TileArtExporter.MAX_EXPORT_PIXELS)
        val decodedLarge = ImageIO.read(ByteArrayInputStream(largePng.pngBytes))
        assertNotNull(decodedLarge)
        assertEquals(largePng.widthPx, decodedLarge.width)
        assertEquals(largePng.heightPx, decodedLarge.height)
    }
}
