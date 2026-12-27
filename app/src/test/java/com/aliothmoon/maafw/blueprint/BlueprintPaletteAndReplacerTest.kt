package com.aliothmoon.maafw.blueprint

import kotlinx.serialization.json.Json
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

class BlueprintPaletteAndReplacerTest {
    private val lenientJson = Json { ignoreUnknownKeys = true }

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun `disk road_materials json stays 100 percent aligned with BlueprintMaterialCatalog`() {
        val candidates = listOf(
            File("resource/resource/data/blueprint/road_materials.json"),
            File("../resource/resource/data/blueprint/road_materials.json"),
            File("../../resource/resource/data/blueprint/road_materials.json"),
        )
        val diskFile = candidates.firstOrNull { it.isFile }
        assertNotNull("Expected road_materials.json on disk", diskFile)
        val parsed = lenientJson.decodeFromString(
            RoadMaterialCatalogDocument.serializer(),
            diskFile!!.readText(Charsets.UTF_8),
        )
        assertEquals(29, parsed.materials.size)
        assertEquals(15, parsed.stamps.size)
        assertEquals(BlueprintMaterialCatalog.builtInMaterials, parsed.materials)
        assertEquals(BlueprintMaterialCatalog.builtInStamps, parsed.stamps)
    }

    @Test
    fun `palette matcher maps pure colors accurately under both DE2000 and tileArt RGB`() {
        // 6x3 图像：左 3x3 为城市柏油路标准色 #514646，右 3x3 为度假海浪路标准色 #37babb
        val w = 6
        val h = 3
        val pixels = IntArray(w * h) { idx ->
            val col = idx % w
            if (col < 3) 0xFF514646.toInt() else 0xFF37BABB.toInt()
        }
        for (metric in listOf(PaletteDistanceMetric.CIELAB_DE2000, PaletteDistanceMetric.TILEART_WEIGHTED_RGB)) {
            val res = BlueprintPaletteMatcher.matchArgbImage(
                srcWidth = w,
                srcHeight = h,
                argbPixels = pixels,
                config = PaletteMatchConfig(
                    targetWidth = 6,
                    targetHeight = 3,
                    anchorGx = 400,
                    anchorGz = 200,
                    metric = metric,
                    pack3x3 = true,
                ),
            )
            assertEquals(9, res.materialCounts["tile-26-urban-asphalt"])
            assertEquals(9, res.materialCounts["tile-22-resort-wave"])
            assertEquals(2, res.packed3x3Count)
            assertEquals(0, res.packed1x1Count)
            val validation = BlueprintValidator.validate(res.document)
            assertTrue("Generated document must pass BlueprintValidator: $validation", validation.valid)
        }
    }

    @Test
    fun `palette matcher respects allowedMaterialIds filter, alpha skip, and despeckle`() {
        // 3x3 绿色棋格区域，但中心放 1 个红色孤点；开启 despeckle 后应合并成完整 3x3
        val pixels = IntArray(9) { 0xFF80C1AA.toInt() }
        pixels[4] = 0xFFD95242.toInt()
        val smoothed = BlueprintPaletteMatcher.matchArgbImage(
            srcWidth = 3,
            srcHeight = 3,
            argbPixels = pixels,
            config = PaletteMatchConfig(
                targetWidth = 3,
                targetHeight = 3,
                despeckleIsolated = true,
                pack3x3 = true,
            ),
        )
        assertEquals(9, smoothed.materialCounts["tile-09-green-checker"])
        assertEquals(1, smoothed.packed3x3Count)
        assertEquals(0, smoothed.packed1x1Count)

        // 限制只允许 2 种材质，且透明像素跳过
        val twoPx = intArrayOf(0x00000000, 0xFFD95242.toInt())
        val restricted = BlueprintPaletteMatcher.matchArgbImage(
            srcWidth = 2,
            srcHeight = 1,
            argbPixels = twoPx,
            config = PaletteMatchConfig(
                targetWidth = 2,
                targetHeight = 1,
                allowedMaterialIds = setOf("tile-01-raw-sand", "tile-17-grid-red-brick"),
            ),
        )
        assertNull(restricted.cells[0].materialId)
        assertEquals("tile-17-grid-red-brick", restricted.cells[1].materialId)
    }

    @Test
    fun `one-click material replacement supports global, selection, color group, unsupported auto-map, KEEP guard, and undo`() {
        // 6x3：左 3x3 = tile-16-rhombus-flower(red)，右 3x3 = tile-17-grid-red-brick(red)
        val pixels = IntArray(18) { i ->
            if (i % 6 < 3) 0xFFD95242.toInt() else 0xFFA04D35.toInt()
        }
        val base = BlueprintPaletteMatcher.matchArgbImage(
            srcWidth = 6,
            srcHeight = 3,
            argbPixels = pixels,
            config = PaletteMatchConfig(targetWidth = 6, targetHeight = 3, anchorGx = 400, anchorGz = 200),
        ).document

        // 1. 全图一键替换：把菱花砖路换成井格红砖路 -> 左右合并，仍是 2 个 3x3 且只剩 1 种材质
        val history = BlueprintEditHistory(base)
        val r1 = BlueprintMaterialReplacer.replaceMaterial(
            document = history.current,
            fromMaterialId = "tile-16-rhombus-flower",
            toMaterialId = "tile-17-grid-red-brick",
        )
        assertEquals(9, r1.replacedCellCount)
        assertEquals(1, r1.afterSummary.size)
        assertEquals("tile-17-grid-red-brick", r1.afterSummary[0].materialId)
        assertEquals(18, r1.afterSummary[0].cellCount)
        assertEquals(2, r1.packed3x3After)
        history.push(r1.document)
        assertTrue(history.canUndo)
        assertEquals(base, history.undo())
        assertEquals(r1.document, history.redo())

        // 2. 按颜色组一键替换：把全部 red 族替换为 tile-26-urban-asphalt
        val rGroup = BlueprintMaterialReplacer.replaceColorGroup(
            document = base,
            fromColorGroup = "red",
            toMaterialId = "城市柏油路",
        )
        assertEquals(18, rGroup.replacedCellCount)
        assertEquals(1, rGroup.afterSummary.size)
        assertEquals("tile-26-urban-asphalt", rGroup.afterSummary[0].materialId)

        // 3. 局部选区替换：仅替换左半边 x=400..402
        val rLocal = BlueprintMaterialReplacer.replaceMaterial(
            document = rGroup.document,
            fromMaterialId = "tile-26-urban-asphalt",
            toMaterialId = "tile-22-resort-wave",
            selectionRect = GridRect(400, 198, 3, 3),
        )
        assertEquals(9, rLocal.replacedCellCount)
        assertEquals(2, rLocal.afterSummary.size)

        // 4. 未解锁材质一键自动映射：账号只解锁了 tile-01-raw-sand 与 tile-20-starlight-stone
        val rAuto = BlueprintMaterialReplacer.replaceUnsupportedMaterials(
            document = base,
            unlockedMaterialIds = setOf("tile-01-raw-sand", "tile-20-starlight-stone"),
        )
        assertEquals(18, rAuto.replacedCellCount)
        assertTrue(rAuto.afterSummary.all { it.materialId in setOf("tile-01-raw-sand", "tile-20-starlight-stone") })
        // 红色砖视觉上远近于暖沙色而非绿色星石
        assertEquals("tile-01-raw-sand", rAuto.afterSummary.first().materialId)

        // 5. KEEP 保护区绝不被替换覆写
        val protectedDoc = base.copy(protectedZones = listOf(GridRect(400, 200, 1, 1)))
        val rProt = BlueprintMaterialReplacer.replaceMaterial(
            document = protectedDoc,
            fromMaterialId = "tile-16-rhombus-flower",
            toMaterialId = "tile-22-resort-wave",
            respectProtected = true,
        )
        assertEquals(8, rProt.replacedCellCount)
        assertEquals(1, rProt.skippedProtectedCount)
        assertFalse(rProt.document.targets.any { t ->
            t.set.materialId == "tile-22-resort-wave" && t.footprintCells().contains(WorldCell(400, 200))
        })
    }

    @Test
    fun `imports PC island-roads-v1 JSON and tileArt CSV seamlessly through BlueprintPackStore`() {
        val piRoot = tempFolder.newFolder("pi_root")
        val store = BlueprintPackStore(piRoot)

        // 1. tileArt CSV 导入
        val csv = """
            行,列,地砖编号,地砖名称,印花,朝向（上右下左）
            1,1,A,野趣沙土路,,
            1,2,B,原始沙土路,─,左右
            2,1,AA,城市柏油路,,
        """.trimIndent()
        val csvRes = store.importStream(
            input = csv.toByteArray(Charsets.UTF_8).inputStream(),
            fileName = "pixel_art.csv",
            name = "TileArt Import",
            activate = true,
        )
        assertTrue(csvRes is BlueprintPackImportResult.Success)
        val loadedCsv = store.getActivePack()!!
        val csvSummary = BlueprintMaterialReplacer.summarizeMaterials(loadedCsv.document)
        assertEquals(3, csvSummary.size)
        assertTrue(loadedCsv.document.targets.any { it.set.materialId == "tile-01-raw-sand" && it.set.stampId == "line_h" })

        // 2. PC island-roads-v1 JSON 导入（含 locked 保护格）
        val cells = (0 until 400).map { idx ->
            when {
                idx == 0 -> "null"
                idx in 1..9 -> "\"local-sand\""
                idx == 20 -> "\"local-checker\""
                else -> "null"
            }
        }
        val locked = (0 until 400).map { idx -> if (idx == 0) "true" else "false" }
        val roadJson = """
            {
              "format": "island-roads-v1",
              "cols": 20,
              "rows": 20,
              "cells": [${cells.joinToString(",")}],
              "locked": [${locked.joinToString(",")}]
            }
        """.trimIndent()
        val jsonRes = store.importStream(
            input = roadJson.toByteArray(Charsets.UTF_8).inputStream(),
            fileName = "pc_roads.json",
            name = "PC Island Roads",
            activate = true,
        )
        assertTrue(jsonRes is BlueprintPackImportResult.Success)
        val loadedRoad = store.getActivePack()!!
        assertEquals(1, loadedRoad.document.protectedZones.size)
        val roadSummary = BlueprintMaterialReplacer.summarizeMaterials(loadedRoad.document)
        assertEquals(9, roadSummary.first { it.materialId == "tile-01-raw-sand" }.cellCount)
        assertEquals(1, roadSummary.first { it.materialId == "tile-09-green-checker" }.cellCount)

        // 3. 紧凑 2D 矩阵 CSV 导入（3x3 自动合并 + 1x1 + 空位跳过 + 可选材质:印花）
        val matrixCsv = """
            B,B,B,V
            B,B,B,V:line_h
            B,B,B,.
        """.trimIndent()
        val matrixRes = store.importStream(
            input = matrixCsv.toByteArray(Charsets.UTF_8).inputStream(),
            fileName = "matrix_2d.csv",
            name = "Compact 2D Matrix",
            activate = true,
        )
        assertTrue(matrixRes is BlueprintPackImportResult.Success)
        val loadedMatrix = store.getActivePack()!!
        val matrixSummary = BlueprintMaterialReplacer.summarizeMaterials(loadedMatrix.document)
        assertEquals(9, matrixSummary.first { it.materialId == "tile-01-raw-sand" }.cellCount)
        assertEquals(2, matrixSummary.first { it.materialId == "tile-21-retro-street" }.cellCount)
        assertEquals(1, loadedMatrix.document.targets.count { it.width == 3 && it.height == 3 })
        assertTrue(loadedMatrix.document.targets.any { it.set.materialId == "tile-21-retro-street" && it.set.stampId == "line_h" })

        // 3b. 2D 矩阵 CSV 首行全为 `材质:印花` 复合令牌时不得误判为表头而丢行
        val stampedFirstRowCsv = """
            B:corner_se,B:line_h,B:corner_sw
            B:line_v,V,B:line_v
            B:corner_ne,B:line_h,B:corner_nw
        """.trimIndent()
        val stampedRes = store.importStream(
            input = stampedFirstRowCsv.toByteArray(Charsets.UTF_8).inputStream(),
            fileName = "stamped_first_row.csv",
            name = "Stamped First Row",
            activate = false,
        )
        assertTrue(stampedRes is BlueprintPackImportResult.Success)
        val stampedDoc = store.loadPack((stampedRes as BlueprintPackImportResult.Success).meta.packId)!!.document
        val stampedCells = stampedDoc.targets.flatMap { t -> t.footprintCells().map { it to t.set.stampId } }
        assertEquals(9, stampedCells.size)
        assertEquals(8, stampedCells.count { it.second != null })
        assertTrue(stampedDoc.targets.any { it.set.stampId == "corner_se" })
        assertTrue(stampedDoc.targets.any { it.set.stampId == "corner_nw" })

        // 4. reanchorDocument 支持按 top_left 与 center 平移到地图指定位置（如地图右上方 NE#2 (468, 279)）
        val movedCenter = BlueprintMaterialReplacer.reanchorDocument(
            document = loadedMatrix.document,
            targetGx = 468,
            targetGz = 279,
            anchorByCenter = true,
        )
        assertEquals(loadedMatrix.document.revision + 1, movedCenter.revision)
        val movedCells = movedCenter.targets.flatMap { it.footprintCells() }
        val minGx = movedCells.minOf { it.gx }
        val maxGx = movedCells.maxOf { it.gx }
        val minGz = movedCells.minOf { it.gz }
        val maxGz = movedCells.maxOf { it.gz }
        assertEquals(468, Math.floorDiv(minGx + maxGx, 2))
        assertEquals(279, Math.floorDiv(minGz + maxGz, 2))

        // 5. BlueprintSitePlanner 自动在缓存岛屿地图右上方规划无障碍纯平地基
        val isleDir = java.io.File(piRoot, "cache/islands/test_isle_ne").apply { mkdirs() }
        val cols = 40
        val rows = 40
        val gxMin = 400
        val gzMin = 200
        java.io.File(isleDir, "bpp_terrain.json").writeText(
            """{"cols":$cols,"rows":$rows,"grid_gx_min":$gxMin,"grid_gz_min":$gzMin}""",
            Charsets.UTF_8,
        )
        val gridRaw = ByteArray(cols * rows) { 4 } // 默认深海不可建
        val elevRaw = ByteArray(cols * rows) { 0 }
        val tzRaw = ByteArray(cols * rows) { 0 }
        // 在右上方 (c=22..37, r=2..17 -> gx=422..437, gz=222..237) 放置纯平高程 2 的无障碍空地
        for (r in 2..17) {
            for (c in 22..37) {
                val i = r * cols + c
                gridRaw[i] = 0
                elevRaw[i] = 2
                tzRaw[i] = 0x80.toByte()
            }
        }
        fun writeBin(name: String, magic: String, payload: ByteArray) {
            val hdr = ByteArray(24)
            magic.toByteArray(Charsets.US_ASCII).copyInto(hdr, 0)
            java.io.File(isleDir, name).writeBytes(hdr + payload)
        }
        writeBin("grid.bin", "PMGD", gridRaw)
        writeBin("elevation.bin", "PMEL", elevRaw)
        writeBin("terrain_zones.bin", "PMTZ", tzRaw)

        val plan = BlueprintSitePlanner.planBestSites(
            piRoot = piRoot,
            width = 10,
            height = 8,
            islandId = "test_isle_ne",
            quadrant = "top_right",
            marginCells = 2,
        ).getOrThrow()
        assertTrue(plan.candidates.isNotEmpty())
        val best = plan.candidates.first()
        assertTrue(best.foundationReady)
        assertEquals(0, best.obstacleCells)
        assertEquals(0, best.levelingNeededCells)
        assertEquals(2, best.targetElevationLayer)
        assertTrue(best.minGx >= 422 && best.maxGx <= 437)
        assertTrue(best.minGz >= 222 && best.maxGz <= 237)

        // 6. Shift-Left 悬崖断层退让验证：北侧紧邻可走低台（elev=1）时必须主动退离断崖 >=4 格，绝不擦边黄虚线建造界！
        val cliffIsleDir = java.io.File(piRoot, "cache/islands/test_isle_cliff").apply { mkdirs() }
        java.io.File(cliffIsleDir, "bpp_terrain.json").writeText(
            """{"cols":40,"rows":40,"grid_gx_min":400,"grid_gz_min":200}""",
            Charsets.UTF_8,
        )
        val cGrid = ByteArray(40 * 40) { 0 }
        val cElev = ByteArray(40 * 40) { 1 } // 默认全图可走低台 (elev=1)
        val cTz = ByteArray(40 * 40) { 0x80.toByte() }
        // 高原台地 elev=2 位于 r=6..25, c=15..35 (gz=214..233, gx=415..435)，r=0..5 为可走低台断崖外侧
        for (r in 6..25) {
            for (c in 15..35) {
                cElev[r * 40 + c] = 2
            }
        }
        fun writeCliffBin(name: String, magic: String, payload: ByteArray) {
            val hdr = ByteArray(24)
            magic.toByteArray(Charsets.US_ASCII).copyInto(hdr, 0)
            java.io.File(cliffIsleDir, name).writeBytes(hdr + payload)
        }
        writeCliffBin("grid.bin", "PMGD", cGrid)
        writeCliffBin("elevation.bin", "PMEL", cElev)
        writeCliffBin("terrain_zones.bin", "PMTZ", cTz)

        val cliffPlan = BlueprintSitePlanner.planBestSites(
            piRoot = piRoot,
            width = 10,
            height = 8,
            islandId = "test_isle_cliff",
            quadrant = "top_right",
            marginCells = 2,
        ).getOrThrow()
        assertTrue(cliffPlan.candidates.isNotEmpty())
        val cliffBest = cliffPlan.candidates.first()
        assertTrue(cliffBest.foundationReady)
        // 台地北缘在 gz=233 (r=6)，要求候选区北缘退让 >=4 格（maxGz <= 229）且东缘退让 >=4 格（maxGx <= 431）
        assertTrue("Expected maxGz <= 229 (4 cells south of cliff gz=233), got ${cliffBest.maxGz}", cliffBest.maxGz <= 229)
        assertTrue("Expected maxGx <= 431 (4 cells west of cliff gx=435), got ${cliffBest.maxGx}", cliffBest.maxGx <= 431)
    }
}
