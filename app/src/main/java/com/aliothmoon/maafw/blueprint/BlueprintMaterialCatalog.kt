package com.aliothmoon.maafw.blueprint

import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import java.io.File
import java.util.Locale

@Serializable
data class RoadStampSpec(
    val id: String,
    val index: Int,
    val type: String,
    val symbol: String,
    val mask: Int,
    val coverage: Double,
)

@Serializable
data class RoadMaterialSpec(
    val id: String,
    val index: Int,
    @SerialName("csv_code")
    val csvCode: String,
    @SerialName("name_zh")
    val nameZh: String,
    @SerialName("name_en")
    val nameEn: String,
    val aliases: List<String> = emptyList(),
    @SerialName("match_hex")
    val matchHex: String,
    @SerialName("match_rgb")
    val matchRgb: List<Int>,
    @SerialName("preview_rgb")
    val previewRgb: List<Int>,
    @SerialName("color_group")
    val colorGroup: String,
    @SerialName("ublk_field8_id")
    val ublkField8Id: Int? = null,
    @SerialName("local_road_key")
    val localRoadKey: String? = null,
) {
    fun matchArgb(): Int = rgbToArgb(matchRgb)
    fun previewArgb(): Int = rgbToArgb(previewRgb)

    companion object {
        internal fun rgbToArgb(rgb: List<Int>): Int {
            val r = rgb.getOrElse(0) { 0 }.coerceIn(0, 255)
            val g = rgb.getOrElse(1) { 0 }.coerceIn(0, 255)
            val b = rgb.getOrElse(2) { 0 }.coerceIn(0, 255)
            return (0xFF shl 24) or (r shl 16) or (g shl 8) or b
        }
    }
}

@Serializable
data class RoadMaterialCatalogDocument(
    @SerialName("schema_version")
    val schemaVersion: Int = 1,
    val source: String = "PetitPlanet-TileArt-29-road-palette",
    @SerialName("grass_rgb")
    val grassRgb: List<Int> = listOf(150, 202, 104),
    @SerialName("stamp_ink_rgb")
    val stampInkRgb: List<Int> = listOf(255, 255, 241),
    @SerialName("stamp_mix_cost")
    val stampMixCost: Double = 65.0,
    val stamps: List<RoadStampSpec> = emptyList(),
    val materials: List<RoadMaterialSpec> = emptyList(),
)

/**
 * 29 种游戏铺装路砖与 15 种有向白线印花单一真源目录。
 *
 * - 匹配色板（`matchRgb`）与日光渲染预览色（`previewRgb`）解耦，避免游戏日光偏暖导致色差偏移；
 * - 运行时优先从 `<piRoot>/data/blueprint/road_materials.json` 读取，缺失时无缝回退至与 JSON 逐项对齐的内置常量表。
 */
object BlueprintMaterialCatalog {
    const val REL_CATALOG_PATH = "data/blueprint/road_materials.json"

    private val json = Json {
        ignoreUnknownKeys = true
        isLenient = true
    }

    val grassRgb: IntArray = intArrayOf(150, 202, 104)
    val stampInkRgb: IntArray = intArrayOf(255, 255, 241)
    const val stampMixCost: Double = 65.0

    val builtInStamps: List<RoadStampSpec> = listOf(
        RoadStampSpec("line_v", 0, "line", "│", 5, 0.19),
        RoadStampSpec("line_h", 1, "line", "─", 10, 0.19),
        RoadStampSpec("tee_e", 2, "tee", "├", 7, 0.267),
        RoadStampSpec("tee_s", 3, "tee", "┬", 14, 0.267),
        RoadStampSpec("tee_w", 4, "tee", "┤", 13, 0.267),
        RoadStampSpec("tee_n", 5, "tee", "┴", 11, 0.267),
        RoadStampSpec("cross", 6, "cross", "┼", 15, 0.344),
        RoadStampSpec("corner_se", 7, "corner", "┌", 6, 0.19),
        RoadStampSpec("corner_sw", 8, "corner", "┐", 12, 0.19),
        RoadStampSpec("corner_nw", 9, "corner", "┘", 9, 0.19),
        RoadStampSpec("corner_ne", 10, "corner", "└", 3, 0.19),
        RoadStampSpec("arc_se", 11, "arc", "╭", 6, 0.149),
        RoadStampSpec("arc_sw", 12, "arc", "╮", 12, 0.149),
        RoadStampSpec("arc_nw", 13, "arc", "╯", 9, 0.149),
        RoadStampSpec("arc_ne", 14, "arc", "╰", 3, 0.149),
    )

    val builtInMaterials: List<RoadMaterialSpec> = listOf(
        RoadMaterialSpec("tile-00-wild-sand", 0, "A", "野趣沙土路", "Wild Sand Path", listOf("野趣沙土"), "#c69657", listOf(198, 150, 87), listOf(204, 158, 91), "sand", null, null),
        RoadMaterialSpec("tile-01-raw-sand", 1, "B", "原始沙土路", "Raw Sand Path", listOf("原始沙土", "沙土路"), "#f1a34e", listOf(241, 163, 78), listOf(242, 169, 83), "sand", null, "local-sand"),
        RoadMaterialSpec("tile-02-farm-soil", 2, "C", "耕种土路", "Farm Soil Path", listOf("耕种土", "农田土路"), "#884920", listOf(136, 73, 32), listOf(210, 150, 31), "earth", null, "local-farm"),
        RoadMaterialSpec("tile-03-blue-checker", 3, "D", "蓝色棋格路", "Blue Checker Path", listOf("蓝色棋格", "蓝棋格路"), "#6087a4", listOf(96, 135, 164), listOf(114, 144, 159), "blue", null, null),
        RoadMaterialSpec("tile-04-classic-wood", 4, "E", "经典木纹砖路", "Classic Wood Brick", listOf("经典木纹砖", "木纹砖路"), "#e7af64", listOf(231, 175, 100), listOf(233, 180, 103), "wood", null, null),
        RoadMaterialSpec("tile-05-classic-mosaic", 5, "F", "经典拼花砖路", "Classic Mosaic Brick", listOf("经典拼花砖", "拼花砖路"), "#f4dfb0", listOf(244, 223, 176), listOf(245, 222, 169), "cream", null, null),
        RoadMaterialSpec("tile-06-plaza-stone", 6, "G", "广场石砖路", "Plaza Stone Brick", listOf("广场石砖"), "#c0c5b6", listOf(192, 197, 182), listOf(224, 230, 192), "stone", null, null),
        RoadMaterialSpec("tile-07-diamond-mosaic", 7, "H", "菱形拼花砖路", "Diamond Mosaic Brick", listOf("菱形拼花砖"), "#fff2ce", listOf(255, 242, 206), listOf(254, 239, 196), "cream", null, null),
        RoadMaterialSpec("tile-08-fan-brick", 8, "I", "扇形拼砖路", "Fan Stone Brick", listOf("扇形拼砖", "fan_stone"), "#c6e1d5", listOf(198, 225, 213), listOf(204, 224, 202), "green", null, null),
        RoadMaterialSpec("tile-09-green-checker", 9, "J", "绿色棋格路", "Green Checker Path", listOf("绿色棋格", "绿棋格路"), "#80c1aa", listOf(128, 193, 170), listOf(143, 196, 164), "green", null, "local-checker"),
        RoadMaterialSpec("tile-10-ripple-terracotta", 10, "K", "波纹陶土砖路", "Ripple Terracotta", listOf("波纹陶土砖"), "#e2a366", listOf(226, 163, 102), listOf(235, 197, 129), "terracotta", null, null),
        RoadMaterialSpec("tile-11-park-stone", 11, "L", "公园石板路", "Park Stone Slab", listOf("公园石板", "path-park-stone"), "#927260", listOf(146, 114, 96), listOf(226, 199, 144), "stone", 10, null),
        RoadMaterialSpec("tile-12-pink-checker", 12, "M", "粉色棋格路", "Pink Checker Path", listOf("粉色棋格", "粉棋格路"), "#ed91a0", listOf(237, 145, 160), listOf(238, 153, 155), "pink", null, null),
        RoadMaterialSpec("tile-13-yellow-checker", 13, "N", "黄色棋格路", "Yellow Checker Path", listOf("黄色棋格", "黄棋格路"), "#f8d357", listOf(248, 211, 87), listOf(248, 211, 91), "yellow", null, null),
        RoadMaterialSpec("tile-14-flower-path", 14, "O", "花径砖路", "Flower Brick Path", listOf("花径砖"), "#a26940", listOf(162, 105, 64), listOf(200, 149, 83), "earth", null, null),
        RoadMaterialSpec("tile-15-courtyard-gravel", 15, "P", "庭院碎石路", "Courtyard Gravel", listOf("庭院碎石", "path-garden-stone"), "#d0ac77", listOf(208, 172, 119), listOf(213, 177, 119), "sand", 19, null),
        RoadMaterialSpec("tile-16-rhombus-flower", 16, "Q", "菱花砖路", "Rhombus Flower Brick", listOf("菱花砖"), "#d95242", listOf(217, 82, 66), listOf(221, 98, 73), "red", null, null),
        RoadMaterialSpec("tile-17-grid-red-brick", 17, "R", "井格红砖路", "Grid Red Brick", listOf("井格红砖"), "#a04d35", listOf(160, 77, 53), listOf(171, 93, 61), "red", null, null),
        RoadMaterialSpec("tile-18-warm-yellow-brick", 18, "S", "暖黄石砖路", "Warm Yellow Stone", listOf("暖黄石砖"), "#e8db9a", listOf(232, 219, 154), listOf(234, 218, 150), "yellow", null, "local-brick"),
        RoadMaterialSpec("tile-19-brocade-brick", 19, "T", "锦花砖路", "Brocade Brick Path", listOf("锦花砖"), "#baa0a0", listOf(186, 160, 160), listOf(194, 166, 155), "pink", null, null),
        RoadMaterialSpec("tile-20-starlight-stone", 20, "U", "灿烂星石路", "Starlight Stone Path", listOf("灿烂星石"), "#50947b", listOf(80, 148, 123), listOf(100, 156, 123), "green", null, null),
        RoadMaterialSpec("tile-21-retro-street", 21, "V", "复古街区路", "Retro Street Path", listOf("复古街区", "retro_street"), "#da854e", listOf(218, 133, 78), listOf(222, 143, 83), "terracotta", null, null),
        RoadMaterialSpec("tile-22-resort-wave", 22, "W", "度假海浪路", "Resort Wave Path", listOf("度假海浪"), "#37babb", listOf(55, 186, 187), listOf(78, 189, 179), "cyan", null, null),
        RoadMaterialSpec("tile-23-simple-brick", 23, "X", "朴素砖路", "Simple Brick Path", listOf("朴素砖", "path-simple-brick"), "#b98b74", listOf(185, 139, 116), listOf(193, 148, 117), "earth", null, null),
        RoadMaterialSpec("tile-24-flowerbed-path", 24, "Y", "简易花坛路", "Simple Flowerbed Path", listOf("简易花坛"), "#a86453", listOf(168, 100, 83), listOf(178, 114, 88), "red", null, null),
        RoadMaterialSpec("tile-25-square-brick", 25, "Z", "四方砖路", "Square Brick Path", listOf("四方砖", "square_stone"), "#ccd0ac", listOf(204, 208, 172), listOf(209, 209, 166), "stone", null, null),
        RoadMaterialSpec("tile-26-urban-asphalt", 26, "AA", "城市柏油路", "Urban Asphalt Road", listOf("城市柏油", "柏油路", "urban_asphalt"), "#514646", listOf(81, 70, 70), listOf(157, 160, 119), "dark", null, null),
        RoadMaterialSpec("tile-27-ripple-red-brick", 27, "AB", "波纹红砖路", "Ripple Red Brick", listOf("波纹红砖"), "#d67658", listOf(214, 118, 88), listOf(218, 130, 92), "terracotta", null, null),
        RoadMaterialSpec("tile-28-meadow-flower", 28, "AC", "花野栖居花径路", "Meadow Flower Path", listOf("花野栖居花径", "花野花径"), "#378373", listOf(55, 131, 115), listOf(78, 141, 116), "green", null, null),
    )

    val colorGroups: List<String> = listOf(
        "sand", "earth", "wood", "cream", "yellow", "terracotta", "red", "pink", "green", "cyan", "blue", "stone", "dark",
    )

    private val byId: Map<String, RoadMaterialSpec> = builtInMaterials.associateBy { it.id }
    private val byIndex: Map<Int, RoadMaterialSpec> = builtInMaterials.associateBy { it.index }
    private val byCsvCode: Map<String, RoadMaterialSpec> = builtInMaterials.associateBy { it.csvCode.uppercase(Locale.ROOT) }
    private val byLocalKey: Map<String, RoadMaterialSpec> = builtInMaterials.mapNotNull { m ->
        m.localRoadKey?.let { it.lowercase(Locale.ROOT) to m }
    }.toMap()
    private val byStampId: Map<String, RoadStampSpec> = builtInStamps.associateBy { it.id }
    private val byStampSymbol: Map<String, RoadStampSpec> = builtInStamps.associateBy { it.symbol }

    fun loadFromPiRootOrDefault(piRoot: File?): RoadMaterialCatalogDocument {
        if (piRoot != null) {
            val candidates = listOf(
                File(piRoot, "overrides/$REL_CATALOG_PATH"),
                File(piRoot, REL_CATALOG_PATH),
                File(piRoot, "resource/$REL_CATALOG_PATH"),
            )
            for (f in candidates) {
                if (f.isFile) {
                    val parsed = runCatching {
                        json.decodeFromString(RoadMaterialCatalogDocument.serializer(), f.readText(Charsets.UTF_8))
                    }.getOrNull()
                    if (parsed != null && parsed.materials.isNotEmpty()) {
                        return parsed
                    }
                }
            }
        }
        return RoadMaterialCatalogDocument(
            stamps = builtInStamps,
            materials = builtInMaterials,
        )
    }

    fun findById(materialId: String?): RoadMaterialSpec? {
        val key = materialId?.trim()?.takeIf { it.isNotEmpty() } ?: return null
        return byId[key]
    }

    fun findByIndex(index: Int): RoadMaterialSpec? = byIndex[index]

    fun findStampById(stampId: String?): RoadStampSpec? {
        val key = stampId?.trim()?.takeIf { it.isNotEmpty() } ?: return null
        return byStampId[key] ?: byStampSymbol[key]
    }

    /** 按材质 ID、索引号、CSV 字母码、`island-roads-v1` 键、中英文名或别名解析目标路砖。 */
    fun resolve(query: String?, materials: List<RoadMaterialSpec> = builtInMaterials): RoadMaterialSpec? {
        val raw = query?.trim()?.takeIf { it.isNotEmpty() } ?: return null
        val lower = raw.lowercase(Locale.ROOT)
        val upper = raw.uppercase(Locale.ROOT)
        if (materials === builtInMaterials) {
            byId[raw]?.let { return it }
            byLocalKey[lower]?.let { return it }
            byCsvCode[upper]?.let { return it }
            raw.toIntOrNull()?.let { idx -> byIndex[idx]?.let { return it } }
        }
        for (m in materials) {
            if (m.id.equals(raw, ignoreCase = true) ||
                m.csvCode.equals(raw, ignoreCase = true) ||
                m.nameZh == raw ||
                m.nameEn.equals(raw, ignoreCase = true) ||
                m.localRoadKey?.equals(raw, ignoreCase = true) == true ||
                m.aliases.any { it.equals(raw, ignoreCase = true) }
            ) {
                return m
            }
        }
        raw.toIntOrNull()?.let { idx -> materials.firstOrNull { it.index == idx }?.let { return it } }
        return null
    }
}
