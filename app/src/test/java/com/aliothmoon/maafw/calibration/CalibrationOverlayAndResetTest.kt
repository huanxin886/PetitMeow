package com.aliothmoon.maafw.calibration

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.nio.file.Files
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import kotlin.math.abs

class CalibrationOverlayAndResetTest {

    @Test
    fun `全部51个槽位均有显式语义图标映射且预览默认直径在合法区间内`() {
        assertEquals(18, CalibrationCatalog.pointSlots.size)
        assertEquals(33, CalibrationCatalog.roiSlots.size)

        for (slot in CalibrationCatalog.allSlots) {
            val spec = CalibrationVisualCatalog.specFor(slot)
            assertNotEquals(
                "slot ${slot.key} (${slot.kind}) must have an explicit semantic icon instead of fallback",
                CalibrationIconKind.GENERIC_TARGET,
                spec.icon,
            )
            assertTrue(
                "defaultPreviewDiameter720 out of bounds for ${slot.key}: ${spec.defaultPreviewDiameter720}",
                spec.defaultPreviewDiameter720 in
                    CalibrationVisualCatalog.PREVIEW_DIAMETER_MIN_PX..CalibrationVisualCatalog.PREVIEW_DIAMETER_MAX_PX,
            )
            if (slot.kind == SlotKind.ROI) {
                assertEquals("ROI slot ${slot.key} should use RECT shape", CalibrationOverlayShape.RECT, spec.shape)
            } else {
                assertTrue(
                    "POINT slot ${slot.key} should use CIRCLE or PILL shape",
                    spec.shape == CalibrationOverlayShape.CIRCLE || spec.shape == CalibrationOverlayShape.PILL,
                )
            }
        }

        // 核验大钮/摇杆/小功能钮具有合理的初始尺寸层级
        val joystick = CalibrationVisualCatalog.specForKey("joystick_center", SlotKind.POINT)
        val cast = CalibrationVisualCatalog.specForKey("cast_button", SlotKind.POINT)
        val phone = CalibrationVisualCatalog.specForKey("phone_button", SlotKind.POINT)
        assertTrue(joystick.defaultPreviewDiameter720 > cast.defaultPreviewDiameter720)
        assertTrue(cast.defaultPreviewDiameter720 > phone.defaultPreviewDiameter720)
    }

    @Test
    fun `未知槽位键安全回落到兜底图标与形状`() {
        val unknownPt = CalibrationVisualCatalog.specForKey("future_unknown_button", SlotKind.POINT)
        assertEquals(CalibrationIconKind.GENERIC_TARGET, unknownPt.icon)
        assertEquals(CalibrationOverlayShape.CIRCLE, unknownPt.shape)
        assertEquals(CalibrationVisualCatalog.DEFAULT_FALLBACK_DIAMETER_PX, unknownPt.defaultPreviewDiameter720)

        val unknownRoi = CalibrationVisualCatalog.specForKey("future_unknown_roi", SlotKind.ROI)
        assertEquals(CalibrationIconKind.GENERIC_TARGET, unknownRoi.icon)
        assertEquals(CalibrationOverlayShape.RECT, unknownRoi.shape)
    }

    @Test
    fun `预览尺寸裁剪步进与跨分辨率画布缩放换算准确`() {
        assertEquals(24, CalibrationVisualCatalog.clampPreviewDiameter(-10))
        assertEquals(24, CalibrationVisualCatalog.clampPreviewDiameter(0))
        assertEquals(24, CalibrationVisualCatalog.clampPreviewDiameter(24))
        assertEquals(88, CalibrationVisualCatalog.clampPreviewDiameter(88))
        assertEquals(160, CalibrationVisualCatalog.clampPreviewDiameter(160))
        assertEquals(160, CalibrationVisualCatalog.clampPreviewDiameter(300))

        assertEquals(24, CalibrationVisualCatalog.stepPreviewDiameter(26, -1))
        assertEquals(92, CalibrationVisualCatalog.stepPreviewDiameter(88, +1))
        assertEquals(160, CalibrationVisualCatalog.stepPreviewDiameter(158, +1))

        // 1280x720 零安全区、canvasScale=1.0 时，直径 100 -> 半径 50px
        val r720 = CalibrationVisualCatalog.previewRadiusOnCanvasPx(
            diameter720 = 100,
            frameWidth = 1280,
            frameHeight = 720,
            insets = SafeInsetsPx(),
            canvasScale = 1f,
        )
        assertEquals(50f, r720, 0.01f)

        // 1920x1080（MatchHeight scale=1.5）且画布缩放 2.0x 时，直径 100 -> 50 * 1.5 * 2 = 150px
        val r1080 = CalibrationVisualCatalog.previewRadiusOnCanvasPx(
            diameter720 = 100,
            frameWidth = 1920,
            frameHeight = 1080,
            insets = SafeInsetsPx(),
            canvasScale = 2f,
        )
        assertEquals(150f, r1080, 0.01f)

        // 带安全区（top+bottom=64 -> safeH=1200 -> scale=1200/720）
        val rSafe = CalibrationVisualCatalog.previewRadiusOnCanvasPx(
            diameter720 = 120,
            frameWidth = 2780,
            frameHeight = 1264,
            insets = SafeInsetsPx(left = 96, top = 16, right = 0, bottom = 48),
            canvasScale = 0.5f,
        )
        val expected = (120 * 0.5 * (1200.0 / 720.0) * 0.5).toFloat()
        assertEquals(expected, rSafe, 0.02f)
    }

    @Test
    fun `内置默认基线完整覆盖全部51槽位且修改态与单键及全部重置正确`() {
        val defaults = CalibrationProfileDefaults.builtInDefaultProfile()
        assertEquals(18, defaults.points.size)
        assertEquals(33, defaults.rois.size)
        assertEquals(0, CalibrationProfileDefaults.modifiedSlotCount(defaults, defaults))

        val castSlot = CalibrationCatalog.pointSlots.first { it.key == "cast_button" }
        val phoneSlot = CalibrationCatalog.pointSlots.first { it.key == "phone_button" }
        val biteSlot = CalibrationCatalog.roiSlots.first { it.key == "bite_search" }

        // 修改 2 个点位和 1 个 ROI（含改锚点边、改坐标、改 ROI 尺寸）
        val modified = defaults.copy(
            points = defaults.points +
                ("cast_button" to PointSpec("top_left", 999.0, 520.0)) +
                ("phone_button" to PointSpec("top_left", 80.0, 48.0)),
            rois = defaults.rois +
                ("bite_search" to RoiSpec("center", -500.0, -300.0, 960.0, 540.0)),
        )

        assertTrue(CalibrationProfileDefaults.isSlotModified(modified, defaults, castSlot))
        assertTrue(CalibrationProfileDefaults.isSlotModified(modified, defaults, phoneSlot))
        assertTrue(CalibrationProfileDefaults.isSlotModified(modified, defaults, biteSlot))
        assertEquals(3, CalibrationProfileDefaults.modifiedSlotCount(modified, defaults))

        // 单键重置 cast_button：只恢复 cast_button 的默认锚点与坐标，保留其余 2 项修改
        val afterSingleReset = CalibrationProfileDefaults.resetSlot(modified, defaults, castSlot)
        assertFalse(CalibrationProfileDefaults.isSlotModified(afterSingleReset, defaults, castSlot))
        assertEquals(defaults.points["cast_button"], afterSingleReset.points["cast_button"])
        assertTrue(CalibrationProfileDefaults.isSlotModified(afterSingleReset, defaults, phoneSlot))
        assertTrue(CalibrationProfileDefaults.isSlotModified(afterSingleReset, defaults, biteSlot))
        assertEquals(2, CalibrationProfileDefaults.modifiedSlotCount(afterSingleReset, defaults))

        // 重置全部：全部 51 项恢复默认，修改计数归零
        val afterResetAll = CalibrationProfileDefaults.resetAll(afterSingleReset, defaults)
        assertEquals(0, CalibrationProfileDefaults.modifiedSlotCount(afterResetAll, defaults))
        assertEquals(defaults.points, afterResetAll.points)
        assertEquals(defaults.rois, afterResetAll.rois)
        assertEquals(1, afterResetAll.schemaVersion)
        assertEquals(CoordMath.REF_HEIGHT, afterResetAll.refHeight, 0.001)
        assertEquals("MatchHeight", afterResetAll.scalingMode)
    }

    @Test
    fun `ROI居中缩放遵守最小边与画面边界且往返CoordMath无损`() {
        val current = PixelRect(x = 400, y = 200, w = 200, h = 100) // center = (500, 250)
        val resized = CalibrationProfileDefaults.resizeRoiAroundCenter(
            current = current,
            newWidth = 300,
            newHeight = 160,
            frameWidth = 1280,
            frameHeight = 720,
        )
        assertEquals(300, resized.w)
        assertEquals(160, resized.h)
        assertEquals(350, resized.x)
        assertEquals(170, resized.y)

        // 超出屏幕边界时自动向内回弹裁剪
        val clamped = CalibrationProfileDefaults.resizeRoiAroundCenter(
            current = PixelRect(x = 1200, y = 680, w = 60, h = 40),
            newWidth = 2000,
            newHeight = 4,
            frameWidth = 1280,
            frameHeight = 720,
        )
        assertEquals(0, clamped.x)
        assertEquals(1280, clamped.w)
        assertEquals(CalibrationVisualCatalog.ROI_MIN_EDGE_PX, clamped.h)
        assertTrue(clamped.y >= 0 && clamped.y + clamped.h <= 720)

        // 经 CoordMath 正反换算误差 <= 1px
        val spec = CoordMath.pixelToRoi(resized, Anchor.CENTER, 1280, 720)
        val back = CoordMath.roiToPixel(spec, 1280, 720)
        assertTrue(abs(back.x - resized.x) <= 1 && abs(back.y - resized.y) <= 1)
        assertTrue(abs(back.w - resized.w) <= 1 && abs(back.h - resized.h) <= 1)
    }

    @Test
    fun `CalibrationStorage读写JSON契约与默认基线归一化兼容1080p预设`() {
        val tempRoot = Files.createTempDirectory("petit-cal-test-").toFile()
        try {
            // 无预设文件时 loadDefaultProfile 回落内置完整 51 槽位基线
            val fallbackDefaults = CalibrationStorage.loadDefaultProfile(tempRoot)
            assertEquals(18, fallbackDefaults.points.size)
            assertEquals(33, fallbackDefaults.rois.size)

            // 模拟 1080p 预设文件，应自动归一化回 720.0 基准高度且不破坏契约
            val presetFile = File(tempRoot, "resource/presets/default_anchors.json")
            presetFile.parentFile?.mkdirs()
            presetFile.writeText(
                """
                {
                  "schema_version": 1,
                  "name": "default_1920x1080",
                  "ref_width": 1920,
                  "ref_height": 1080.0,
                  "scaling_mode": "MatchHeight",
                  "points": {
                    "cast_button": { "anchor": "bottom_right", "dx": -216.0, "dy": -261.0 }
                  },
                  "rois": {}
                }
                """.trimIndent(),
                Charsets.UTF_8,
            )
            val normalizedDefaults = CalibrationStorage.loadDefaultProfile(tempRoot)
            assertEquals(720.0, normalizedDefaults.refHeight, 0.001)
            val cast = normalizedDefaults.points.getValue("cast_button")
            assertEquals(-144.0, cast.dx, 0.01)
            assertEquals(-174.0, cast.dy, 0.01)
            assertEquals(18, normalizedDefaults.points.size)
            assertEquals(33, normalizedDefaults.rois.size)

            // 保存后的 JSON 仅包含 schema v1 契约字段，且可原样回读
            val savedFile = CalibrationStorage.saveProfile(tempRoot, 1280, 720, normalizedDefaults)
            assertTrue(savedFile.isFile)
            val rawJson = savedFile.readText(Charsets.UTF_8)
            assertFalse("saved JSON must not contain UI preview fields", rawJson.contains("previewDiameter"))
            assertTrue(rawJson.contains("\"schema_version\": 1"))
            val reloaded = CalibrationStorage.loadProfile(tempRoot, 1280, 720)
            assertEquals(normalizedDefaults.points, reloaded.points)
            assertEquals(normalizedDefaults.rois, reloaded.rois)
        } finally {
            tempRoot.deleteRecursively()
        }
    }

    @Test
    fun `07-04 CalibrationStorage导入同卷合并原子切换，第2个文件失败完整回滚不留半新半旧`() {
        val tempRoot = Files.createTempDirectory("petit_cal_tx_test").toFile()
        try {
            val overridesDir = File(tempRoot, "overrides")
            val oldProfile = File(overridesDir, "calibration/1280x720.json").apply {
                parentFile!!.mkdirs()
                writeText("""{"schema_version":1,"old":true}""", Charsets.UTF_8)
            }
            val keepImage = File(overridesDir, "images/keep.png").apply {
                parentFile!!.mkdirs()
                writeText("orig-img", Charsets.UTF_8)
            }

            fun makeZip(entries: Map<String, String>): ByteArray = ByteArrayOutputStream().apply {
                ZipOutputStream(this).use { zip ->
                    for ((path, content) in entries) {
                        zip.putNextEntry(ZipEntry(path))
                        zip.write(content.toByteArray(Charsets.UTF_8))
                        zip.closeEntry()
                    }
                }
            }.toByteArray()

            // 1. 损坏校准 JSON 在合并前即被拒绝，原 overrides/ 完好不动
            val corruptZip = makeZip(mapOf("calibration/1280x720.json" to "{not-valid-json"))
            val corruptThrown = runCatching {
                CalibrationStorage.importCalibrationZip(tempRoot, ByteArrayInputStream(corruptZip))
            }.exceptionOrNull()
            assertTrue("Expected IOException for corrupt JSON", corruptThrown is IOException)
            assertEquals("""{"schema_version":1,"old":true}""", oldProfile.readText(Charsets.UTF_8))

            // 2. 第 2 个文件写入抛 IOException：原 overrides/ 零改动，无残留暂存目录
            val twoFileZip = makeZip(
                mapOf(
                    "overrides/calibration/1280x720.json" to """{"schema_version":1,"old":false}""",
                    "overrides/images/new.png" to "new-img",
                ),
            )
            var count = 0
            val ioThrown = runCatching {
                CalibrationStorage.importCalibrationZipInternal(tempRoot, ByteArrayInputStream(twoFileZip)) { src, dst ->
                    count++
                    if (count == 2) throw IOException("simulated disk full on 2nd file")
                    src.copyTo(dst, overwrite = true)
                }
            }.exceptionOrNull()
            assertTrue("Expected IOException on 2nd file", ioThrown is IOException)
            assertEquals("""{"schema_version":1,"old":true}""", oldProfile.readText(Charsets.UTF_8))
            assertEquals("orig-img", keepImage.readText(Charsets.UTF_8))
            assertFalse(File(overridesDir, "images/new.png").exists())
            assertTrue(tempRoot.listFiles { f -> f.name.startsWith("overrides.") }.orEmpty().isEmpty())

            // 3. 合法导入原子切换，保留原有未覆写文件并更新目标文件
            val imported = CalibrationStorage.importCalibrationZip(tempRoot, ByteArrayInputStream(twoFileZip))
            assertEquals(2, imported)
            assertEquals("""{"schema_version":1,"old":false}""", oldProfile.readText(Charsets.UTF_8))
            assertEquals("orig-img", keepImage.readText(Charsets.UTF_8))
            assertEquals("new-img", File(overridesDir, "images/new.png").readText(Charsets.UTF_8))
            assertTrue(tempRoot.listFiles { f -> f.name.startsWith("overrides.") }.orEmpty().isEmpty())
        } finally {
            tempRoot.deleteRecursively()
        }
    }
}
