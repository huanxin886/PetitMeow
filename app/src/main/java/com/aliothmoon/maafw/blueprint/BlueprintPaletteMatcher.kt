package com.aliothmoon.maafw.blueprint

import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.intOrNull
import java.util.Locale
import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.atan2
import kotlin.math.cbrt
import kotlin.math.cos
import kotlin.math.exp
import kotlin.math.max
import kotlin.math.min
import kotlin.math.pow
import kotlin.math.roundToInt
import kotlin.math.sin
import kotlin.math.sqrt

enum class PaletteDistanceMetric(val wireName: String) {
    /** 国际照明委员会 CIELAB ΔE2000，视觉色差更精准（推荐用于照片与复杂色彩）。 */
    CIELAB_DE2000("de2000"),

    /** 与电脑端 tileArt `engine.ts` 完全对齐的感知加权 RGB 平方距离。 */
    TILEART_WEIGHTED_RGB("tileart_rgb"),
    ;

    companion object {
        fun fromWire(value: String?): PaletteDistanceMetric = when (value?.trim()?.lowercase()) {
            "tileart_rgb", "weighted_rgb", "rgb" -> TILEART_WEIGHTED_RGB
            else -> CIELAB_DE2000
        }
    }
}

enum class PaletteMatchMode(val wireName: String) {
    TILE_ONLY("tile"),
    TILE_AND_STAMP("both"),
    STAMP_ONLY("stamp"),
    ;

    companion object {
        fun fromWire(value: String?): PaletteMatchMode = when (value?.trim()?.lowercase()) {
            "both", "tile_and_stamp" -> TILE_AND_STAMP
            "stamp", "stamp_only" -> STAMP_ONLY
            else -> TILE_ONLY
        }
    }
}

data class PaletteMatchConfig(
    val targetWidth: Int,
    val targetHeight: Int,
    val anchorGx: Int = 400,
    val anchorGz: Int = 200,
    val buildLevel: Int = 1,
    val mode: PaletteMatchMode = PaletteMatchMode.TILE_ONLY,
    val metric: PaletteDistanceMetric = PaletteDistanceMetric.CIELAB_DE2000,
    /** 允许参与匹配的路砖材质 ID 白名单；为空则启用全部 29 种路砖。 */
    val allowedMaterialIds: Set<String> = emptySet(),
    /** `STAMP_ONLY` 模式下使用的底砖材质 ID（默认城市柏油路）。 */
    val stampBaseMaterialId: String = "tile-26-urban-asphalt",
    /** 孤点降噪：4 邻域中 >=3 格为同一材质时吸收孤立单格，提升 3x3 打包率。 */
    val despeckleIsolated: Boolean = false,
    /** 是否在导出 `BlueprintDocument` 时自动执行同材质 3x3 最大化打包。 */
    val pack3x3: Boolean = true,
)

data class MatchedGridCell(
    val col: Int,
    val row: Int,
    val gx: Int,
    val gz: Int,
    val materialId: String?,
    val stampId: String? = null,
    val locked: Boolean = false,
)

data class PaletteMatchResult(
    val width: Int,
    val height: Int,
    val anchorGx: Int,
    val anchorGz: Int,
    val cells: List<MatchedGridCell>,
    val materialCounts: Map<String, Int>,
    val stampCount: Int,
    val packed3x3Count: Int,
    val packed1x1Count: Int,
    val document: BlueprintDocument,
)

enum class LockedDimensionAxis {
    WIDTH,
    HEIGHT,
}

data class LockedDimensionResult(
    val width: Int,
    val height: Int,
    val clamped: Boolean = false,
    val overflow: Boolean = false,
    val rawComputed: Int = 0,
)

/**
 * 图片 / 像素网格 → 星球 29 种路砖颜色与材质匹配器 + 多格式蓝图导入编译器（纯 JVM 零 Android 依赖）。
 *
 * 算法要点：
 * 1. 固定匹配色板与日光预览色分离，避免游戏光影系统偏色；
 * 2. 3×3 子像素超采样（总 Alpha < 3.6/9 留空不铺）抑制边缘锯齿；
 * 3. 支持 1×1 至 160×160 自由宽高与锁比计算、CIELAB ΔE2000 与 `tileArt` 加权 RGB 双距离指标 + 可选 15 向白线印花混色；
 * 4. 内置 9 种扫描序最优 3×3 打包（稠密网格零装箱快路径 + 稀疏回退），与 C++ `blueprint_plan_compiler` 同构。
 */
object BlueprintPaletteMatcher {
    const val MIN_CANVAS_SIDE: Int = 1
    const val MAX_CANVAS_SIDE: Int = 160
    const val DEFAULT_CANVAS_SIDE: Int = 20
    const val MAX_CANVAS_CELLS: Int = MAX_CANVAS_SIDE * MAX_CANVAS_SIDE
    val CANVAS_SIZE_PRESETS: List<Int> = listOf(12, 20, 32, 48, 80, 120, 160)

    private const val POW25_7: Double = 6103515625.0
    private const val DENSE_PACK_MAX_AREA: Long = 262_144L

    /**
     * 按源图宽高比计算锁比后的画布宽高（范围 [minSide]..[maxSide]，对齐电脑端 `Beads.proportionalSize`）。
     *
     * 当按比例推导的另一轴超出边界时安全夹紧至边界并标记 [LockedDimensionResult.clamped] / [LockedDimensionResult.overflow]。
     */
    fun computeLockedDimensions(
        srcWidth: Int,
        srcHeight: Int,
        editedValue: Int,
        editedAxis: LockedDimensionAxis = LockedDimensionAxis.WIDTH,
        minSide: Int = MIN_CANVAS_SIDE,
        maxSide: Int = MAX_CANVAS_SIDE,
    ): LockedDimensionResult {
        val safeMin = minSide.coerceAtLeast(1)
        val safeMax = maxSide.coerceAtLeast(safeMin)
        val fixed = editedValue.coerceIn(safeMin, safeMax)
        if (srcWidth <= 0 || srcHeight <= 0) {
            return LockedDimensionResult(
                width = fixed,
                height = fixed,
                clamped = editedValue != fixed,
                overflow = editedValue > safeMax,
                rawComputed = fixed,
            )
        }
        val rawOther = when (editedAxis) {
            LockedDimensionAxis.WIDTH ->
                ((fixed.toDouble() * srcHeight.toDouble()) / srcWidth.toDouble()).roundToInt()
            LockedDimensionAxis.HEIGHT ->
                ((fixed.toDouble() * srcWidth.toDouble()) / srcHeight.toDouble()).roundToInt()
        }
        val clampedOther = rawOther.coerceIn(safeMin, safeMax)
        val width = if (editedAxis == LockedDimensionAxis.WIDTH) fixed else clampedOther
        val height = if (editedAxis == LockedDimensionAxis.WIDTH) clampedOther else fixed
        return LockedDimensionResult(
            width = width,
            height = height,
            clamped = (editedValue != fixed) || (rawOther != clampedOther),
            overflow = (editedValue > safeMax) || (rawOther > safeMax),
            rawComputed = rawOther,
        )
    }

    /**
     * 按源图宽高比将较长边对齐到 [presetMaxEdge]（1..160），用于点选预设尺寸时避免拉伸变形。
     */
    fun computeLockedDimensionsForPreset(
        srcWidth: Int,
        srcHeight: Int,
        presetMaxEdge: Int,
        minSide: Int = MIN_CANVAS_SIDE,
        maxSide: Int = MAX_CANVAS_SIDE,
    ): LockedDimensionResult {
        val axis = if (srcWidth >= srcHeight) LockedDimensionAxis.WIDTH else LockedDimensionAxis.HEIGHT
        return computeLockedDimensions(
            srcWidth = srcWidth,
            srcHeight = srcHeight,
            editedValue = presetMaxEdge,
            editedAxis = axis,
            minSide = minSide,
            maxSide = maxSide,
        )
    }

    private fun pow7(x: Double): Double {
        val x2 = x * x
        val x4 = x2 * x2
        return x4 * x2 * x
    }
    private val json = Json {
        ignoreUnknownKeys = true
        isLenient = true
    }

    private val stampArmPositions = intArrayOf(1, 3, 5, 7)
    private val stampArmBits = intArrayOf(1, 8, 2, 4)

    private val stampMasks: List<DoubleArray> = BlueprintMaterialCatalog.builtInStamps.map { st ->
        val m = DoubleArray(9)
        m[4] = if (st.type == "arc") 0.12 else 0.68
        for (i in 0 until 4) {
            if ((st.mask and stampArmBits[i]) != 0) {
                m[stampArmPositions[i]] = if (st.type == "arc") 0.29 else 0.53
            }
        }
        m
    }

    data class LabColor(val l: Double, val a: Double, val b: Double)

    fun rgbToLab(r: Double, g: Double, b: Double): LabColor {
        fun lin(c: Double): Double {
            val v = (c / 255.0).coerceIn(0.0, 1.0)
            return if (v <= 0.04045) v / 12.92 else ((v + 0.055) / 1.055).pow(2.4)
        }
        val rl = lin(r)
        val gl = lin(g)
        val bl = lin(b)
        val x = (0.4124564 * rl + 0.3575761 * gl + 0.1804375 * bl) / 0.95047
        val y = (0.2126729 * rl + 0.7151522 * gl + 0.0721750 * bl) / 1.00000
        val z = (0.0193339 * rl + 0.1191920 * gl + 0.9503041 * bl) / 1.08883
        fun f(t: Double): Double = if (t > 0.008856) cbrt(t) else (7.787 * t + 16.0 / 116.0)
        val fx = f(x)
        val fy = f(y)
        val fz = f(z)
        return LabColor(
            l = 116.0 * fy - 16.0,
            a = 500.0 * (fx - fy),
            b = 200.0 * (fy - fz),
        )
    }

    /** 标准 CIELAB ΔE2000 感知色差。 */
    fun deltaE2000(c1: LabColor, c2: LabColor): Double {
        val avgL = (c1.l + c2.l) * 0.5
        val c1Mag = sqrt(c1.a * c1.a + c1.b * c1.b)
        val c2Mag = sqrt(c2.a * c2.a + c2.b * c2.b)
        val avgC = (c1Mag + c2Mag) * 0.5
        val avgC7 = pow7(avgC)
        val g = 0.5 * (1.0 - sqrt(avgC7 / (avgC7 + POW25_7)))
        val a1p = (1.0 + g) * c1.a
        val a2p = (1.0 + g) * c2.a
        val c1p = sqrt(a1p * a1p + c1.b * c1.b)
        val c2p = sqrt(a2p * a2p + c2.b * c2.b)
        val avgCp = (c1p + c2p) * 0.5

        fun hueDeg(b: Double, ap: Double): Double {
            if (b == 0.0 && ap == 0.0) return 0.0
            val deg = atan2(b, ap) * 180.0 / PI
            return if (deg >= 0.0) deg else deg + 360.0
        }
        val h1p = hueDeg(c1.b, a1p)
        val h2p = hueDeg(c2.b, a2p)

        val dLp = c2.l - c1.l
        val dCp = c2p - c1p
        val dhp = when {
            c1p * c2p == 0.0 -> 0.0
            abs(h2p - h1p) <= 180.0 -> h2p - h1p
            h2p - h1p > 180.0 -> h2p - h1p - 360.0
            else -> h2p - h1p + 360.0
        }
        val dHp = 2.0 * sqrt(c1p * c2p) * sin((dhp * 0.5) * PI / 180.0)
        val avgHp = when {
            c1p * c2p == 0.0 -> h1p + h2p
            abs(h1p - h2p) <= 180.0 -> (h1p + h2p) * 0.5
            h1p + h2p < 360.0 -> (h1p + h2p + 360.0) * 0.5
            else -> (h1p + h2p - 360.0) * 0.5
        }
        val t = 1.0 -
            0.17 * cos((avgHp - 30.0) * PI / 180.0) +
            0.24 * cos((2.0 * avgHp) * PI / 180.0) +
            0.32 * cos((3.0 * avgHp + 6.0) * PI / 180.0) -
            0.20 * cos((4.0 * avgHp - 63.0) * PI / 180.0)
        val thetaNorm = (avgHp - 275.0) / 25.0
        val dTheta = 30.0 * exp(-(thetaNorm * thetaNorm))
        val avgCp7 = pow7(avgCp)
        val rc = 2.0 * sqrt(avgCp7 / (avgCp7 + POW25_7))
        val avgLM50 = avgL - 50.0
        val avgLM50Sq = avgLM50 * avgLM50
        val sl = 1.0 + (0.015 * avgLM50Sq) / sqrt(20.0 + avgLM50Sq)
        val sc = 1.0 + 0.045 * avgCp
        val sh = 1.0 + 0.015 * avgCp * t
        val rt = -sin(2.0 * dTheta * PI / 180.0) * rc
        val lTerm = dLp / sl
        val cTerm = dCp / sc
        val hTerm = dHp / sh
        return sqrt(max(0.0, lTerm * lTerm + cTerm * cTerm + hTerm * hTerm + rt * cTerm * hTerm))
    }

    /** 与电脑端 `tileArt/engine.ts:75-84` 严格一致的加权 RGB 平方距离。 */
    fun weightedRgbDistanceSq(r1: Double, g1: Double, b1: Double, r2: Double, g2: Double, b2: Double): Double {
        val dr = r1 - r2
        val dg = g1 - g2
        val db = b1 - b2
        val dl = 0.26 * dr + 0.65 * dg + 0.09 * db
        return 2.0 * dr * dr + 3.0 * dg * dg + db * db + dl * dl
    }

    fun relativeLightness(r: Double, g: Double, b: Double): Double =
        (0.26 * r + 0.65 * g + 0.09 * b) / 255.0

    /** 在候选材质中寻找与目标 RGB 最接近的一种路砖。 */
    fun findClosestMaterial(
        r: Int,
        g: Int,
        b: Int,
        candidates: List<RoadMaterialSpec> = BlueprintMaterialCatalog.builtInMaterials,
        metric: PaletteDistanceMetric = PaletteDistanceMetric.CIELAB_DE2000,
    ): RoadMaterialSpec {
        require(candidates.isNotEmpty()) { "Material candidate list must not be empty." }
        val srcLab = if (metric == PaletteDistanceMetric.CIELAB_DE2000) rgbToLab(r.toDouble(), g.toDouble(), b.toDouble()) else null
        var best = candidates.first()
        var bestLoss = Double.POSITIVE_INFINITY
        for (m in candidates) {
            val mr = m.matchRgb[0].toDouble()
            val mg = m.matchRgb[1].toDouble()
            val mb = m.matchRgb[2].toDouble()
            val loss = if (srcLab != null) {
                deltaE2000(srcLab, rgbToLab(mr, mg, mb))
            } else {
                weightedRgbDistanceSq(r.toDouble(), g.toDouble(), b.toDouble(), mr, mg, mb)
            }
            if (loss < bestLoss) {
                bestLoss = loss
                best = m
            }
        }
        return best
    }

    private data class CandidateOption(
        val material: RoadMaterialSpec,
        val r: Double,
        val g: Double,
        val b: Double,
        val lab: LabColor,
        val strokeIndices: IntArray,
        val mixPenalty: Double,
    )

    /**
     * 将任意尺寸 ARGB 像素数组按 3×3 超采样匹配为星球路砖蓝图，并生成规范 `world-cell-v1` 文档。
     */
    fun matchArgbImage(
        srcWidth: Int,
        srcHeight: Int,
        argbPixels: IntArray,
        config: PaletteMatchConfig,
        blueprintId: String = "palette_matched_road",
        islandType: String = "default_island",
        catalog: List<RoadMaterialSpec> = BlueprintMaterialCatalog.builtInMaterials,
        protectedZones: List<GridRect> = emptyList(),
    ): PaletteMatchResult {
        require(srcWidth > 0 && srcHeight > 0 && argbPixels.size >= srcWidth * srcHeight) {
            "Invalid source pixel buffer: ${srcWidth}x${srcHeight}, len=${argbPixels.size}."
        }
        val tw = config.targetWidth.coerceIn(MIN_CANVAS_SIDE, MAX_CANVAS_SIDE)
        val th = config.targetHeight.coerceIn(MIN_CANVAS_SIDE, MAX_CANVAS_SIDE)

        val allowed = if (config.allowedMaterialIds.isEmpty()) {
            catalog
        } else {
            catalog.filter { it.id in config.allowedMaterialIds }.ifEmpty { catalog }
        }
        val baseMat = BlueprintMaterialCatalog.resolve(config.stampBaseMaterialId, catalog) ?: allowed.first()

        // 构造候选集合（纯地砖 + 可选白线印花混色）。
        val ink = BlueprintMaterialCatalog.stampInkRgb
        val options = ArrayList<CandidateOption>(allowed.size * 5)
        for (m in allowed) {
            val mr = m.matchRgb[0].toDouble()
            val mg = m.matchRgb[1].toDouble()
            val mb = m.matchRgb[2].toDouble()
            options += CandidateOption(m, mr, mg, mb, rgbToLab(mr, mg, mb), IntArray(0), 0.0)
        }
        if (config.mode == PaletteMatchMode.TILE_AND_STAMP) {
            val mixPenalty = if (config.metric == PaletteDistanceMetric.CIELAB_DE2000) 2.2 else BlueprintMaterialCatalog.stampMixCost
            val buckets = listOf(
                0.19 to intArrayOf(0, 1, 7, 8, 9, 10),
                0.267 to intArrayOf(2, 3, 4, 5),
                0.344 to intArrayOf(6),
                0.149 to intArrayOf(11, 12, 13, 14),
            )
            for (m in allowed) {
                val mr = m.matchRgb[0].toDouble()
                val mg = m.matchRgb[1].toDouble()
                val mb = m.matchRgb[2].toDouble()
                for ((cov, strokes) in buckets) {
                    val cr = mr + (ink[0] - mr) * cov
                    val cg = mg + (ink[1] - mg) * cov
                    val cb = mb + (ink[2] - mb) * cov
                    options += CandidateOption(m, cr, cg, cb, rgbToLab(cr, cg, cb), strokes, mixPenalty)
                }
            }
        }

        // 3×3 超采样每格（与 tileArt 等价的 9 子采样加权平均）；对纯色同值单元格做精确 RGB 缓存，显著加速 160×160 大画布。
        val subW = tw * 3
        val subH = th * 3
        val matGrid = arrayOfNulls<String>(tw * th)
        val stampGrid = arrayOfNulls<String>(tw * th)
        val lightGrid = DoubleArray(tw * th) { -1.0 }
        val insideGrid = BooleanArray(tw * th)
        val subSamples = DoubleArray(9)
        val uniformRgbOptionCache = HashMap<Int, CandidateOption>(256)

        for (row in 0 until th) {
            for (col in 0 until tw) {
                var rSum = 0.0
                var gSum = 0.0
                var bSum = 0.0
                var aSum = 0.0
                var subIdx = 0
                var firstPx = 0
                var allUniform = true
                for (sy in 0 until 3) {
                    val srcY = (((row * 3 + sy) + 0.5) * srcHeight / subH).toInt().coerceIn(0, srcHeight - 1)
                    val rowOffset = srcY * srcWidth
                    for (sx in 0 until 3) {
                        val srcX = (((col * 3 + sx) + 0.5) * srcWidth / subW).toInt().coerceIn(0, srcWidth - 1)
                        val px = argbPixels[rowOffset + srcX]
                        if (subIdx == 0) {
                            firstPx = px
                        } else if (px != firstPx) {
                            allUniform = false
                        }
                        val a = ((px ushr 24) and 0xFF) / 255.0
                        val r = ((px ushr 16) and 0xFF).toDouble()
                        val g = ((px ushr 8) and 0xFF).toDouble()
                        val b = (px and 0xFF).toDouble()
                        rSum += r * a
                        gSum += g * a
                        bSum += b * a
                        aSum += a
                        subSamples[subIdx++] = relativeLightness(r, g, b)
                    }
                }
                val cellIdx = row * tw + col
                if (aSum < 3.6) {
                    continue
                }
                insideGrid[cellIdx] = true
                val avgR = rSum / aSum
                val avgG = gSum / aSum
                val avgB = bSum / aSum
                val avgL = relativeLightness(avgR, avgG, avgB)
                lightGrid[cellIdx] = avgL

                if (config.mode == PaletteMatchMode.STAMP_ONLY) {
                    matGrid[cellIdx] = baseMat.id
                    continue
                }

                val rgbKey = firstPx and 0x00FFFFFF
                val cachedOpt = if (allUniform) uniformRgbOptionCache[rgbKey] else null
                val bestOpt = if (cachedOpt != null) {
                    cachedOpt
                } else {
                    val cellLab = if (config.metric == PaletteDistanceMetric.CIELAB_DE2000) rgbToLab(avgR, avgG, avgB) else null
                    var picked = options.first()
                    var bestLoss = Double.POSITIVE_INFINITY
                    for (opt in options) {
                        val dist = if (cellLab != null) {
                            deltaE2000(cellLab, opt.lab)
                        } else {
                            weightedRgbDistanceSq(avgR, avgG, avgB, opt.r, opt.g, opt.b)
                        }
                        val loss = dist + opt.mixPenalty
                        if (loss < bestLoss) {
                            bestLoss = loss
                            picked = opt
                        }
                    }
                    if (allUniform && uniformRgbOptionCache.size < 4096) {
                        uniformRgbOptionCache[rgbKey] = picked
                    }
                    picked
                }
                matGrid[cellIdx] = bestOpt.material.id
                if (bestOpt.strokeIndices.isNotEmpty()) {
                    var bestStrokeIdx = bestOpt.strokeIndices[0]
                    var bestDot = Double.NEGATIVE_INFINITY
                    for (stIdx in bestOpt.strokeIndices) {
                        val mask = stampMasks[stIdx]
                        var dot = 0.0
                        for (j in 0 until 9) {
                            dot += mask[j] * (subSamples[j] - avgL)
                        }
                        if (dot > bestDot) {
                            bestDot = dot
                            bestStrokeIdx = stIdx
                        }
                    }
                    stampGrid[cellIdx] = BlueprintMaterialCatalog.builtInStamps[bestStrokeIdx].id
                }
            }
        }

        // STAMP_ONLY 半调网点分档（对齐 tileArt 3%-97% 分位拉伸）。
        if (config.mode == PaletteMatchMode.STAMP_ONLY) {
            val validLights = lightGrid.indices.filter { insideGrid[it] }.map { lightGrid[it] }.sorted()
            if (validLights.isNotEmpty()) {
                val low = validLights[(validLights.size * 0.03).toInt().coerceIn(0, validLights.lastIndex)]
                val high = validLights[(validLights.size * 0.97).toInt().coerceIn(0, validLights.lastIndex)]
                val span = high - low
                for (row in 0 until th) {
                    for (col in 0 until tw) {
                        val idx = row * tw + col
                        if (!insideGrid[idx]) continue
                        val rawL = lightGrid[idx]
                        val normL = if (span > 0.25) ((rawL - low) / span).coerceIn(0.0, 1.0) else rawL
                        val stampIndex = when {
                            normL < 0.18 -> -1
                            normL < 0.34 -> 11 // arc
                            normL < 0.46 -> 7  // corner
                            normL < 0.65 -> {
                                val hGrad = abs(sampleLight(lightGrid, insideGrid, tw, th, col + 1, row, rawL) -
                                    sampleLight(lightGrid, insideGrid, tw, th, col - 1, row, rawL))
                                val vGrad = abs(sampleLight(lightGrid, insideGrid, tw, th, col, row + 1, rawL) -
                                    sampleLight(lightGrid, insideGrid, tw, th, col, row - 1, rawL))
                                if (hGrad > vGrad) 0 else 1
                            }
                            normL >= 0.83 -> 6 // cross
                            else -> 2 // tee
                        }
                        if (stampIndex >= 0) {
                            stampGrid[idx] = BlueprintMaterialCatalog.builtInStamps[stampIndex].id
                        }
                    }
                }
            }
        }

        // 可选孤点平滑降噪（仅对无印花格生效，显著提高 3×3 打包率）。
        if (config.despeckleIsolated && config.mode == PaletteMatchMode.TILE_ONLY) {
            val copy = matGrid.clone()
            for (row in 1 until th - 1) {
                for (col in 1 until tw - 1) {
                    val idx = row * tw + col
                    val cur = copy[idx] ?: continue
                    val n = copy[(row - 1) * tw + col]
                    val s = copy[(row + 1) * tw + col]
                    val w = copy[row * tw + (col - 1)]
                    val e = copy[row * tw + (col + 1)]
                    val counts = HashMap<String, Int>(4)
                    for (nb in arrayOf(n, s, w, e)) {
                        if (nb != null) counts[nb] = (counts[nb] ?: 0) + 1
                    }
                    val dominant = counts.maxByOrNull { it.value }
                    if (dominant != null && dominant.value >= 3 && dominant.key != cur) {
                        matGrid[idx] = dominant.key
                    }
                }
            }
        }

        val cells = ArrayList<MatchedGridCell>(tw * th)
        for (row in 0 until th) {
            for (col in 0 until tw) {
                val idx = row * tw + col
                cells += MatchedGridCell(
                    col = col,
                    row = row,
                    gx = config.anchorGx + col,
                    gz = config.anchorGz - row,
                    materialId = matGrid[idx],
                    stampId = stampGrid[idx],
                    locked = false,
                )
            }
        }
        return compileMatchedGrid(
            width = tw,
            height = th,
            anchorGx = config.anchorGx,
            anchorGz = config.anchorGz,
            buildLevel = config.buildLevel,
            cells = cells,
            blueprintId = blueprintId,
            islandType = islandType,
            protectedZones = protectedZones,
            pack3x3 = config.pack3x3,
        )
    }

    private fun sampleLight(
        lights: DoubleArray,
        inside: BooleanArray,
        w: Int,
        h: Int,
        c: Int,
        r: Int,
        fallback: Double,
    ): Double {
        if (c !in 0 until w || r !in 0 until h) return fallback
        val i = r * w + c
        return if (inside[i]) lights[i] else fallback
    }

    /**
     * 导入电脑端 `island-roads-v1` JSON（20×20）或 `tileArt` CSV，编译为规范 `world-cell-v1` 蓝图文档。
     */
    fun importRoadPlanOrCsv(
        rawText: String,
        anchorGx: Int = 400,
        anchorGz: Int = 200,
        buildLevel: Int = 1,
        blueprintId: String = "imported_road_plan",
        islandType: String = "default_island",
        pack3x3: Boolean = true,
    ): Result<PaletteMatchResult> = runCatching {
        val trimmed = rawText.removePrefix("\uFEFF").trim()
        require(trimmed.isNotEmpty()) { "Empty road plan input." }
        if (trimmed.startsWith("{")) {
            importIslandRoadsV1Json(trimmed, anchorGx, anchorGz, buildLevel, blueprintId, islandType, pack3x3)
        } else {
            importTileArtCsv(trimmed, anchorGx, anchorGz, buildLevel, blueprintId, islandType, pack3x3)
        }
    }

    private fun importIslandRoadsV1Json(
        rawJson: String,
        anchorGx: Int,
        anchorGz: Int,
        buildLevel: Int,
        blueprintId: String,
        islandType: String,
        pack3x3: Boolean,
    ): PaletteMatchResult {
        val root = json.parseToJsonElement(rawJson) as? JsonObject
            ?: error("island-roads-v1 JSON root must be an object.")
        val format = (root["format"] as? JsonPrimitive)?.contentOrNull
        require(format == "island-roads-v1") { "Unsupported road plan format: $format" }
        val cols = (root["cols"] as? JsonPrimitive)?.intOrNull ?: 20
        val rows = (root["rows"] as? JsonPrimitive)?.intOrNull ?: 20
        require(cols in 1..160 && rows in 1..160) { "Invalid road grid size: ${cols}x${rows}" }
        val cellsArr = root["cells"] as? JsonArray ?: error("Missing cells array.")
        val lockedArr = root["locked"] as? JsonArray
        require(cellsArr.size == cols * rows) { "cells size mismatch: ${cellsArr.size} != ${cols * rows}" }

        val cells = ArrayList<MatchedGridCell>(cols * rows)
        val protectedRects = ArrayList<GridRect>()
        for (r in 0 until rows) {
            for (c in 0 until cols) {
                val i = r * cols + c
                val locked = (lockedArr?.getOrNull(i) as? JsonPrimitive)?.booleanOrNull == true
                val rawKey = (cellsArr[i] as? JsonPrimitive)?.contentOrNull?.takeIf { it.isNotBlank() }
                val matId = if (locked || rawKey == null) {
                    null
                } else {
                    BlueprintMaterialCatalog.resolve(rawKey)?.id ?: rawKey
                }
                val gx = anchorGx + c
                val gz = anchorGz - r
                if (locked) {
                    protectedRects += GridRect(gx, gz, 1, 1)
                }
                cells += MatchedGridCell(col = c, row = r, gx = gx, gz = gz, materialId = matId, locked = locked)
            }
        }
        return compileMatchedGrid(
            width = cols,
            height = rows,
            anchorGx = anchorGx,
            anchorGz = anchorGz,
            buildLevel = buildLevel,
            cells = cells,
            blueprintId = blueprintId,
            islandType = islandType,
            protectedZones = protectedRects,
            pack3x3 = pack3x3,
        )
    }

    private fun importTileArtCsv(
        rawCsv: String,
        anchorGx: Int,
        anchorGz: Int,
        buildLevel: Int,
        blueprintId: String,
        islandType: String,
        pack3x3: Boolean,
    ): PaletteMatchResult {
        val lines = rawCsv.lineSequence().map { it.trim() }.filter { it.isNotEmpty() }.toList()
        require(lines.isNotEmpty()) { "tileArt CSV must not be empty." }

        val parsed = ArrayList<MatchedGridCell>()
        var maxCol = 0
        var maxRow = 0

        // 优先尝试 5 列明细表格式（含非材质文本表头：行,列,地砖编号,地砖名称[,印花]）
        val headerCols = lines.first().split(',').map { it.trim().trim('"') }
        val looksLikeRowListHeader = lines.size >= 2 &&
            headerCols.size >= 4 &&
            headerCols[0].toIntOrNull() == null &&
            headerCols[1].toIntOrNull() == null &&
            BlueprintMaterialCatalog.resolve(headerCols[0]) == null &&
            BlueprintMaterialCatalog.resolve(headerCols[1]) == null

        if (looksLikeRowListHeader) {
            for (line in lines.drop(1)) {
                val cols = line.split(',').map { it.trim().trim('"') }
                if (cols.size < 4) continue
                val row1 = cols[0].toIntOrNull() ?: continue
                val col1 = cols[1].toIntOrNull() ?: continue
                if (row1 <= 0 || col1 <= 0) continue
                val r = row1 - 1
                val c = col1 - 1
                val code = cols[2]
                val name = cols[3]
                val stampRaw = cols.getOrNull(4).orEmpty()
                val resolvedMat = BlueprintMaterialCatalog.resolve(code) ?: BlueprintMaterialCatalog.resolve(name)
                val resolvedStamp = BlueprintMaterialCatalog.findStampById(stampRaw)?.id
                if (resolvedMat != null) {
                    maxCol = max(maxCol, c)
                    maxRow = max(maxRow, r)
                    parsed += MatchedGridCell(
                        col = c,
                        row = r,
                        gx = anchorGx + c,
                        gz = anchorGz - r,
                        materialId = resolvedMat.id,
                        stampId = resolvedStamp,
                    )
                }
            }
        }

        // 回退至紧凑二维矩阵 CSV（如 `B,B,B,V\nB,B,B,V\nB,B,B,V`，支持空位 `.`/`-`/`KEEP` 与可选 `材质:印花`）
        if (parsed.isEmpty()) {
            val emptyMarkers = setOf("", ".", "-", "_", "empty", "none", "null", "keep", "skip")
            fun parseMatrixCell(rawTok: String): Pair<String, String?>? {
                val tok = rawTok.trim()
                if (tok.lowercase(Locale.ROOT) in emptyMarkers) return null
                BlueprintMaterialCatalog.resolve(tok)?.let { return it.id to null }
                val sepIdx = tok.indexOf(':').takeIf { it > 0 } ?: tok.indexOf('|').takeIf { it > 0 }
                if (sepIdx != null) {
                    val left = tok.substring(0, sepIdx).trim()
                    val right = tok.substring(sepIdx + 1).trim()
                    val candMat = BlueprintMaterialCatalog.resolve(left)
                    val candStamp = BlueprintMaterialCatalog.findStampById(right)
                    if (candMat != null && candStamp != null) {
                        return candMat.id to candStamp.id
                    }
                }
                return null
            }

            val matrixRows = lines.map { line -> line.split(',').map { it.trim().trim('"') } }
            val skipFirstAsHeader = matrixRows.size >= 2 &&
                matrixRows.first().none { tok -> parseMatrixCell(tok) != null }
            val effectiveRows = if (skipFirstAsHeader) matrixRows.drop(1) else matrixRows
            for ((r, rowCols) in effectiveRows.withIndex()) {
                for ((c, rawTok) in rowCols.withIndex()) {
                    val resolved = parseMatrixCell(rawTok) ?: continue
                    maxCol = max(maxCol, c)
                    maxRow = max(maxRow, r)
                    parsed += MatchedGridCell(
                        col = c,
                        row = r,
                        gx = anchorGx + c,
                        gz = anchorGz - r,
                        materialId = resolved.first,
                        stampId = resolved.second,
                    )
                }
            }
        }

        require(parsed.isNotEmpty()) { "No valid road tiles found in tileArt CSV." }
        return compileMatchedGrid(
            width = maxCol + 1,
            height = maxRow + 1,
            anchorGx = anchorGx,
            anchorGz = anchorGz,
            buildLevel = buildLevel,
            cells = parsed,
            blueprintId = blueprintId,
            islandType = islandType,
            protectedZones = emptyList(),
            pack3x3 = pack3x3,
        )
    }

    /**
     * 使用与 C++ `blueprint_plan_compiler` 同构的 9 序最优 3×3 打包，将格网编译为规范 `BlueprintDocument`。
     */
    fun compileMatchedGrid(
        width: Int,
        height: Int,
        anchorGx: Int,
        anchorGz: Int,
        buildLevel: Int,
        cells: List<MatchedGridCell>,
        blueprintId: String,
        islandType: String,
        protectedZones: List<GridRect> = emptyList(),
        pack3x3: Boolean = true,
        revision: Int = 1,
    ): PaletteMatchResult {
        val protectedSet = HashSet<WorldCell>()
        for (p in protectedZones) {
            for (dz in 0 until p.height) {
                for (dx in 0 until p.width) {
                    protectedSet += WorldCell(p.gx + dx, p.gz + dz)
                }
            }
        }

        val matCounts = LinkedHashMap<String, Int>()
        var stampTotal = 0
        data class GroupKey(val materialId: String, val stampId: String?)
        val grouped = LinkedHashMap<GroupKey, MutableList<MatchedGridCell>>()
        for (c in cells) {
            val mat = c.materialId ?: continue
            if (c.locked || WorldCell(c.gx, c.gz) in protectedSet) continue
            matCounts[mat] = (matCounts[mat] ?: 0) + 1
            if (c.stampId != null) stampTotal++
            grouped.getOrPut(GroupKey(mat, c.stampId)) { ArrayList() } += c
        }

        val targets = ArrayList<BlueprintTarget>()
        var packed3x3 = 0
        var packed1x1 = 0
        var seq = 1

        for ((gk, groupCells) in grouped) {
            val avail = groupCells.map { WorldCell(it.gx, it.gz) }.toHashSet()
            val centers3x3 = if (pack3x3 && gk.stampId == null && avail.size >= 9) {
                packOptimal3x3Centers(avail)
            } else {
                emptyList()
            }
            val covered = HashSet<WorldCell>(centers3x3.size * 9)
            val sorted3x3 = centers3x3.sortedWith(compareByDescending<WorldCell> { it.gz }.thenBy { it.gx })
            val matSpec = BlueprintMaterialCatalog.findById(gk.materialId)
            for (center in sorted3x3) {
                for (dz in -1..1) {
                    for (dx in -1..1) {
                        covered += WorldCell(center.gx + dx, center.gz + dz)
                    }
                }
                targets += BlueprintTarget(
                    id = "road3_${seq++}",
                    kind = BlueprintContractConstants.TARGET_KIND_TERRAIN,
                    gx = center.gx - 1,
                    gz = center.gz - 1,
                    width = 3,
                    height = 3,
                    set = BlueprintTargetSet(
                        buildLevel = buildLevel,
                        terrainTag = "road",
                        materialId = gk.materialId,
                        colorId = matSpec?.colorGroup,
                        brushSize = 3,
                    ),
                )
                packed3x3++
            }
            val singles = avail.filter { it !in covered }
                .sortedWith(compareByDescending<WorldCell> { it.gz }.thenBy { it.gx })
            for (wc in singles) {
                targets += BlueprintTarget(
                    id = "road1_${seq++}",
                    kind = BlueprintContractConstants.TARGET_KIND_TERRAIN,
                    gx = wc.gx,
                    gz = wc.gz,
                    width = 1,
                    height = 1,
                    set = BlueprintTargetSet(
                        buildLevel = buildLevel,
                        terrainTag = "road",
                        materialId = gk.materialId,
                        colorId = matSpec?.colorGroup,
                        stampId = gk.stampId,
                        brushSize = 1,
                    ),
                )
                packed1x1++
            }
        }

        val scopeMinGz = anchorGz - (height - 1)
        val scope = listOf(GridRect(gx = anchorGx, gz = scopeMinGz, width = max(1, width), height = max(1, height)))
        val doc = BlueprintDocument(
            schemaVersion = BlueprintContractConstants.SCHEMA_VERSION,
            blueprintId = blueprintId,
            revision = revision,
            templateMapKey = islandType,
            coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
            metersPerCell = BlueprintContractConstants.DEFAULT_METERS_PER_CELL,
            scope = scope,
            protectedZones = protectedZones,
            defaultPolicy = BlueprintContractConstants.DEFAULT_POLICY_KEEP,
            targets = targets,
        )
        return PaletteMatchResult(
            width = width,
            height = height,
            anchorGx = anchorGx,
            anchorGz = anchorGz,
            cells = cells,
            materialCounts = matCounts,
            stampCount = stampTotal,
            packed3x3Count = packed3x3,
            packed1x1Count = packed1x1,
            document = doc,
        )
    }

    /** 9 序最优 3×3 打包（8 轴向扫描序 + 5×5 冲突最少优先序）；稠密画布走零装箱位图快路径保护 160×160 内存与耗时。 */
    internal fun packOptimal3x3Centers(available: Set<WorldCell>): List<WorldCell> {
        if (available.size < 9) return emptyList()
        var availMinGx = Int.MAX_VALUE
        var availMaxGx = Int.MIN_VALUE
        var availMinGz = Int.MAX_VALUE
        var availMaxGz = Int.MIN_VALUE
        for (c in available) {
            if (c.gx < availMinGx) availMinGx = c.gx
            if (c.gx > availMaxGx) availMaxGx = c.gx
            if (c.gz < availMinGz) availMinGz = c.gz
            if (c.gz > availMaxGz) availMaxGz = c.gz
        }
        val boxW = availMaxGx.toLong() - availMinGx.toLong() + 1L
        val boxH = availMaxGz.toLong() - availMinGz.toLong() + 1L
        if (boxW >= 3L && boxH >= 3L && boxW * boxH <= DENSE_PACK_MAX_AREA) {
            return packOptimal3x3CentersDense(
                available = available,
                minGx = availMinGx,
                minGz = availMinGz,
                w = boxW.toInt(),
                h = boxH.toInt(),
            )
        }
        return packOptimal3x3CentersSparse(available)
    }

    private fun packOptimal3x3CentersDense(
        available: Set<WorldCell>,
        minGx: Int,
        minGz: Int,
        w: Int,
        h: Int,
    ): List<WorldCell> {
        val grid = BooleanArray(w * h)
        for (c in available) {
            grid[(c.gz - minGz) * w + (c.gx - minGx)] = true
        }
        val candGrid = BooleanArray(w * h)
        val candList = ArrayList<Int>(available.size)
        for (z in 1 until h - 1) {
            val rowPrev = (z - 1) * w
            val rowCur = z * w
            val rowNext = (z + 1) * w
            for (x in 1 until w - 1) {
                if (grid[rowCur + x] &&
                    grid[rowCur + x - 1] && grid[rowCur + x + 1] &&
                    grid[rowPrev + x - 1] && grid[rowPrev + x] && grid[rowPrev + x + 1] &&
                    grid[rowNext + x - 1] && grid[rowNext + x] && grid[rowNext + x + 1]
                ) {
                    val idx = rowCur + x
                    candGrid[idx] = true
                    candList += idx
                }
            }
        }
        if (candList.isEmpty()) return emptyList()

        val spanX = w.toLong() + 2L
        val spanZ = h.toLong() + 2L
        val orders = ArrayList<IntArray>(9)
        for (swap in booleanArrayOf(false, true)) {
            for (sx in intArrayOf(1, -1)) {
                for (sz in intArrayOf(1, -1)) {
                    orders += candList.sortedWith(
                        compareBy<Int> { idx ->
                            val ax = (idx % w).toLong() * sx
                            val az = (idx / w).toLong() * sz
                            if (swap) ax * spanZ + az else az * spanX + ax
                        }.thenBy { it % w }.thenBy { it / w },
                    ).toIntArray()
                }
            }
        }
        val conflicts = IntArray(w * h)
        for (idx in candList) {
            val cx = idx % w
            val cz = idx / w
            var cnt = 0
            val z0 = max(0, cz - 2)
            val z1 = min(h - 1, cz + 2)
            val x0 = max(0, cx - 2)
            val x1 = min(w - 1, cx + 2)
            for (zz in z0..z1) {
                val base = zz * w
                for (xx in x0..x1) {
                    if (candGrid[base + xx]) cnt++
                }
            }
            conflicts[idx] = cnt
        }
        orders += candList.sortedWith(
            compareBy<Int> { conflicts[it] }.thenBy { it % w }.thenBy { it / w },
        ).toIntArray()

        val usedGen = IntArray(w * h)
        var gen = 0
        var best = IntArray(0)
        val picksBuf = IntArray(candList.size)
        for (ord in orders) {
            gen++
            var pickCount = 0
            for (idx in ord) {
                val rowPrev = idx - w
                val rowNext = idx + w
                if (usedGen[rowPrev - 1] == gen || usedGen[rowPrev] == gen || usedGen[rowPrev + 1] == gen ||
                    usedGen[idx - 1] == gen || usedGen[idx] == gen || usedGen[idx + 1] == gen ||
                    usedGen[rowNext - 1] == gen || usedGen[rowNext] == gen || usedGen[rowNext + 1] == gen
                ) {
                    continue
                }
                picksBuf[pickCount++] = idx
                usedGen[rowPrev - 1] = gen
                usedGen[rowPrev] = gen
                usedGen[rowPrev + 1] = gen
                usedGen[idx - 1] = gen
                usedGen[idx] = gen
                usedGen[idx + 1] = gen
                usedGen[rowNext - 1] = gen
                usedGen[rowNext] = gen
                usedGen[rowNext + 1] = gen
            }
            if (pickCount > best.size) {
                best = picksBuf.copyOf(pickCount)
            }
        }
        return best.map { idx -> WorldCell(gx = minGx + (idx % w), gz = minGz + (idx / w)) }
    }

    private fun packOptimal3x3CentersSparse(available: Set<WorldCell>): List<WorldCell> {
        val candidates = ArrayList<WorldCell>()
        for (c in available) {
            var ok = true
            outer@ for (dz in -1..1) {
                for (dx in -1..1) {
                    if (WorldCell(c.gx + dx, c.gz + dz) !in available) {
                        ok = false
                        break@outer
                    }
                }
            }
            if (ok) candidates += c
        }
        if (candidates.isEmpty()) return emptyList()

        val minGx = candidates.minOf { it.gx }
        val maxGx = candidates.maxOf { it.gx }
        val minGz = candidates.minOf { it.gz }
        val maxGz = candidates.maxOf { it.gz }
        val spanX = (maxGx - minGx).toLong() + 2L
        val spanZ = (maxGz - minGz).toLong() + 2L

        val orders = ArrayList<List<WorldCell>>(9)
        for (swap in booleanArrayOf(false, true)) {
            for (sx in intArrayOf(1, -1)) {
                for (sz in intArrayOf(1, -1)) {
                    orders += candidates.sortedWith(
                        compareBy<WorldCell> { c ->
                            val ax = (c.gx - minGx).toLong() * sx
                            val az = (c.gz - minGz).toLong() * sz
                            if (swap) ax * spanZ + az else az * spanX + ax
                        }.thenBy { it.gx }.thenBy { it.gz },
                    )
                }
            }
        }
        val candSet = candidates.toHashSet()
        val conflicts = HashMap<WorldCell, Int>(candidates.size)
        for (c in candidates) {
            var cnt = 0
            for (dz in -2..2) {
                for (dx in -2..2) {
                    if (WorldCell(c.gx + dx, c.gz + dz) in candSet) cnt++
                }
            }
            conflicts[c] = cnt
        }
        orders += candidates.sortedWith(compareBy<WorldCell> { conflicts[it] ?: 0 }.thenBy { it.gx }.thenBy { it.gz })

        var best: List<WorldCell> = emptyList()
        for (ord in orders) {
            val used = HashSet<WorldCell>(available.size)
            val picks = ArrayList<WorldCell>()
            for (c in ord) {
                var overlaps = false
                outer@ for (dz in -1..1) {
                    for (dx in -1..1) {
                        if (WorldCell(c.gx + dx, c.gz + dz) in used) {
                            overlaps = true
                            break@outer
                        }
                    }
                }
                if (overlaps) continue
                picks += c
                for (dz in -1..1) {
                    for (dx in -1..1) {
                        used += WorldCell(c.gx + dx, c.gz + dz)
                    }
                }
            }
            if (picks.size > best.size) best = picks
        }
        return best
    }
}
