package com.aliothmoon.maafw.blueprint

import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlin.math.floor

/**
 * 星球蓝图 B0.4 冻结协议常量，与 C++ 侧 `world-cell-v1` 及共享看板契约保持逐字一致。
 */
object BlueprintContractConstants {
    const val SCHEMA_VERSION = 1
    const val COORDINATE_VERSION_V1 = "world-cell-v1"
    const val DEFAULT_POLICY_KEEP = "KEEP"
    const val DEFAULT_METERS_PER_CELL = 0.6
    const val TARGET_KIND_TERRAIN = "terrain"
    const val TARGET_KIND_OBJECT = "object"
    /** 单份蓝图施工目标总格数安全上限（与 C++ `kMaxTotalBlueprintCells` 及 `BlueprintPackStore` 对齐）。 */
    const val MAX_TOTAL_BLUEPRINT_CELLS = 50_000
    /** 单份蓝图保护区并集总面积安全上限（覆盖扩图整岛同时阻断巨型保护区 OOM/DoS）。 */
    const val MAX_TOTAL_PROTECTED_CELLS = 200_000L
}

// ============================================================================
// 1. 坐标契约：WorldGridTransformV1（world-cell-v1）
// ============================================================================

/** 离散世界格坐标，扩图与画布边界变化时绝对不变。 */
@Serializable
data class WorldCell(
    val gx: Int,
    val gz: Int,
)

/** 连续世界米制坐标（X 向东增大，Z 向北增大）。 */
@Serializable
data class WorldPoint(
    val x: Double,
    val z: Double,
)

/** 画布离散格索引（col 向东增大，row 向南增大，合法范围 `0 <= col < width`、`0 <= row < height`）。 */
@Serializable
data class CanvasCell(
    val col: Int,
    val row: Int,
)

/** 连续画布边界坐标 `(u, v)`，格心位于 `(col + 0.5, row + 0.5)`。 */
@Serializable
data class CanvasContinuousPoint(
    val u: Double,
    val v: Double,
)

/** 快照网格定义参数，实际运行时必须从快照读取，不得写死。 */
@Serializable
data class GridSpec(
    val gxMin: Int,
    val gzMin: Int,
    val width: Int,
    val height: Int,
    val originGx: Int,
    val originGz: Int,
    val metersPerCell: Double = BlueprintContractConstants.DEFAULT_METERS_PER_CELL,
    val coordinateVersion: String = BlueprintContractConstants.COORDINATE_VERSION_V1,
) {
    init {
        require(width > 0) { "GridSpec.width must be positive, got $width" }
        require(height > 0) { "GridSpec.height must be positive, got $height" }
        require(gxMin.toLong() + width.toLong() <= Int.MAX_VALUE.toLong()) {
            "GridSpec gx range overflows 32-bit Int: gxMin=$gxMin, width=$width"
        }
        require(gzMin.toLong() + height.toLong() <= Int.MAX_VALUE.toLong()) {
            "GridSpec gz range overflows 32-bit Int: gzMin=$gzMin, height=$height"
        }
        require(metersPerCell.isFinite() && metersPerCell > 0.0) {
            "GridSpec.metersPerCell must be finite and positive, got $metersPerCell"
        }
        require(coordinateVersion == BlueprintContractConstants.COORDINATE_VERSION_V1) {
            "Unsupported GridSpec.coordinateVersion: $coordinateVersion"
        }
    }

    val gxMaxExclusiveLong: Long get() = gxMin.toLong() + width.toLong()
    val gzMaxExclusiveLong: Long get() = gzMin.toLong() + height.toLong()
    val gxMaxExclusive: Int get() = gxMaxExclusiveLong.toInt()
    val gzMaxExclusive: Int get() = gzMaxExclusiveLong.toInt()

    fun containsWorldCell(cell: WorldCell): Boolean {
        val x = cell.gx.toLong()
        val z = cell.gz.toLong()
        return x >= gxMin.toLong() && x < gxMaxExclusiveLong &&
            z >= gzMin.toLong() && z < gzMaxExclusiveLong
    }

    fun containsCanvasCell(canvas: CanvasCell): Boolean =
        canvas.col in 0 until width && canvas.row in 0 until height

    /** 文档 02 中的默认测试样例参数（仅限测试，实际须读快照）。 */
    companion object {
        fun defaultSample(): GridSpec = GridSpec(
            gxMin = 320,
            gzMin = 128,
            width = 208,
            height = 144,
            originGx = 416,
            originGz = 208,
            metersPerCell = 0.6,
            coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
        )
    }
}

/**
 * `world-cell-v1` 坐标变换器，与 `@grid` C++ 实现逐字对齐：
 * - 离散世界格：`gx = floor(X / s + originGx)`、`gz = floor(Z / s + originGz)`（向负无穷取整，严禁向零截断）
 * - 离散画布格：`col = gx - gxMin`、`row = gzMin + H - 1 - gz`
 * - 格心米制：`X = (gx - originGx + 0.5) * s`、`Z = (gz - originGz + 0.5) * s`
 * - 连续画布边界：`u = X / s + originGx - gxMin`、`v = gzMin + H - (Z / s + originGz)`
 *
 * 边界不变量：
 * 1. 连续世界点落格必须先按世界轴 `floor`，再由整数格反转 Z 轴；直接 `floor(v)` 会在水平格线处错偏 1 格。
 * 2. 超出有效画布/网格区域的点一律拒识返回 `null`，绝不吸附到合法边缘。
 */
class WorldGridTransformV1(
    val spec: GridSpec,
) {
    /** 连续世界米制坐标 -> 离散世界格（向负无穷取整，独立于画布裁剪范围，扩图不变）。 */
    fun worldToCell(x: Double, z: Double): WorldCell {
        require(x.isFinite() && z.isFinite()) { "World coordinates must be finite: ($x, $z)" }
        val gx = floor(x / spec.metersPerCell + spec.originGx).toInt()
        val gz = floor(z / spec.metersPerCell + spec.originGz).toInt()
        return WorldCell(gx = gx, gz = gz)
    }

    fun worldToCell(point: WorldPoint): WorldCell = worldToCell(point.x, point.z)

    /** 离散世界格 -> 格心米制坐标。 */
    fun cellToWorldCenter(cell: WorldCell): WorldPoint = WorldPoint(
        x = (cell.gx - spec.originGx + 0.5) * spec.metersPerCell,
        z = (cell.gz - spec.originGz + 0.5) * spec.metersPerCell,
    )

    /** 连续世界米制坐标 -> 连续画布边界 `(u, v)`（不截断、不吸附，供光栅或几何计算）。 */
    fun worldToCanvasContinuous(x: Double, z: Double): CanvasContinuousPoint {
        require(x.isFinite() && z.isFinite()) { "World coordinates must be finite: ($x, $z)" }
        val u = x / spec.metersPerCell + spec.originGx - spec.gxMin
        val v = spec.gzMin + spec.height - (z / spec.metersPerCell + spec.originGz)
        return CanvasContinuousPoint(u = u, v = v)
    }

    fun worldToCanvasContinuous(point: WorldPoint): CanvasContinuousPoint =
        worldToCanvasContinuous(point.x, point.z)

    /** 连续画布边界 `(u, v)` -> 连续世界米制坐标。 */
    fun canvasContinuousToWorld(u: Double, v: Double): WorldPoint {
        require(u.isFinite() && v.isFinite()) { "Canvas continuous coordinates must be finite: ($u, $v)" }
        val x = (u + spec.gxMin - spec.originGx) * spec.metersPerCell
        val z = (spec.gzMin + spec.height - v - spec.originGz) * spec.metersPerCell
        return WorldPoint(x = x, z = z)
    }

    /** 离散世界格 -> 画布离散格；越界返回 `null`（严禁吸附边缘）。 */
    fun cellToCanvasOrNull(cell: WorldCell): CanvasCell? {
        if (!spec.containsWorldCell(cell)) return null
        val col = cell.gx - spec.gxMin
        val row = spec.gzMin + spec.height - 1 - cell.gz
        return CanvasCell(col = col, row = row)
    }

    /** 离散世界格 -> 画布连续格心 `(col + 0.5, row + 0.5)`；越界返回 `null`。 */
    fun cellToCanvasCenterOrNull(cell: WorldCell): CanvasContinuousPoint? {
        val canvas = cellToCanvasOrNull(cell) ?: return null
        return CanvasContinuousPoint(u = canvas.col + 0.5, v = canvas.row + 0.5)
    }

    /** 画布离散格 -> 离散世界格；越界返回 `null`（严禁吸附边缘）。 */
    fun canvasToCellOrNull(canvas: CanvasCell): WorldCell? {
        if (!spec.containsCanvasCell(canvas)) return null
        val gx = spec.gxMin + canvas.col
        val gz = spec.gzMin + spec.height - 1 - canvas.row
        return WorldCell(gx = gx, gz = gz)
    }

    /**
     * 连续世界米制坐标 -> 画布离散格。
     * 先按世界轴 `floor` 得整数世界格，再反转 Z 轴求 `row`，避免水平格线处 `floor(v)` 偏一格。
     */
    fun worldToCanvasCellOrNull(x: Double, z: Double): CanvasCell? {
        if (!x.isFinite() || !z.isFinite()) return null
        return cellToCanvasOrNull(worldToCell(x, z))
    }

    /**
     * 预览画布触点 `(u, v)` -> 画布离散格。
     * 必须先判定点位于有效内容区域 `[0, width) x [0, height)`，画布外点直接拒识返回 `null`。
     */
    fun canvasPointToCanvasCellOrNull(u: Double, v: Double): CanvasCell? {
        if (!u.isFinite() || !v.isFinite()) return null
        if (u < 0.0 || u >= spec.width.toDouble() || v < 0.0 || v >= spec.height.toDouble()) {
            return null
        }
        val col = floor(u).toInt()
        val row = floor(v).toInt()
        return CanvasCell(col = col, row = row).takeIf { spec.containsCanvasCell(it) }
    }

    /** 预览画布触点 `(u, v)` -> 离散世界格；画布外点返回 `null` 不吸附。 */
    fun canvasPointToWorldCellOrNull(u: Double, v: Double): WorldCell? {
        val canvas = canvasPointToCanvasCellOrNull(u, v) ?: return null
        return canvasToCellOrNull(canvas)
    }

    /** 像素坐标 -> 连续画布坐标 `(u, v)`，可用于预览点击前先判有效区。 */
    fun pixelToCanvasContinuous(
        px: Double,
        py: Double,
        originPxX: Double = 0.0,
        originPxY: Double = 0.0,
        cellSizePx: Double = 16.0,
    ): CanvasContinuousPoint {
        require(px.isFinite() && py.isFinite() && originPxX.isFinite() && originPxY.isFinite()) {
            "Pixel coordinates and origin must be finite"
        }
        require(cellSizePx.isFinite() && cellSizePx > 0.0) {
            "cellSizePx must be finite and positive, got $cellSizePx"
        }
        return CanvasContinuousPoint(
            u = (px - originPxX) / cellSizePx,
            v = (py - originPxY) / cellSizePx,
        )
    }

    /** 连续画布坐标 `(u, v)` -> 像素坐标。 */
    fun canvasContinuousToPixel(
        point: CanvasContinuousPoint,
        originPxX: Double = 0.0,
        originPxY: Double = 0.0,
        cellSizePx: Double = 16.0,
    ): Pair<Double, Double> {
        require(cellSizePx.isFinite() && cellSizePx > 0.0) {
            "cellSizePx must be finite and positive, got $cellSizePx"
        }
        return (originPxX + point.u * cellSizePx) to (originPxY + point.v * cellSizePx)
    }
}

// ============================================================================
// 2. 图层可用性 6 态与只读世界快照模型
// ============================================================================

/** 图层可用性 6 态，与 `@snapshot` 冻结契约 1:1 对齐；严禁把缺失/插值判为已知为空。 */
@Serializable
enum class LayerAvailability {
    PRESENT,
    KNOWN_EMPTY,
    MISSING,
    UNREADABLE,
    UNVERIFIED,
    INTERPOLATED,
}

@Serializable
enum class BlueprintLayerKind {
    TERRAIN_HEIGHT,
    NAV_COVERAGE,
    OPEN_AREA,
    RIVER_BANK,
    FISHING,
    CLIFF,
    FARMLAND,
    OBJECTS,
}

@Serializable
data class LayerEvidence(
    val kind: BlueprintLayerKind,
    val availability: LayerAvailability,
    val sourceDigest: String = "",
    val capturedAtMs: Long = 0L,
    val detail: String = "",
)

/**
 * 单格地形原始观测。
 * 只有 `availability == LayerAvailability.PRESENT` 才视为实测有效观测；
 * `INTERPOLATED` / `MISSING` / `UNREADABLE` / `UNVERIFIED` 即使附带数值也绝不能当作施工完成证据。
 */
@Serializable
data class TerrainCellObservation(
    val cell: WorldCell,
    val availability: LayerAvailability,
    val buildLevel: Int? = null,
    val rawHeightMeters: Double? = null,
    val waterPresent: Boolean? = null,
    val terrainTag: String? = null,
    val operable: Boolean = true,
    val blockedReason: String? = null,
    val sourceEvidenceId: String = "",
)

/** 快照中观测到的硬碰撞物件实例。 */
@Serializable
data class ObservedObjectInstance(
    val instanceId: String,
    val catalogId: String? = null,
    val anchor: WorldCell,
    val footprint: Set<WorldCell>,
    val rotationDeg: Int? = null,
    val attributes: Map<String, String> = emptyMap(),
    val availability: LayerAvailability = LayerAvailability.PRESENT,
    val operable: Boolean = true,
    val blockedReason: String? = null,
    val sourceEvidenceId: String = "",
)

/** 面向蓝图三方差分的只读世界快照。 */
@Serializable
data class BlueprintWorldSnapshot(
    val snapshotId: String,
    val accountKey: String,
    val islandInstanceId: String,
    val templateMapKey: String,
    val gameVersion: String,
    val coordinateVersion: String = BlueprintContractConstants.COORDINATE_VERSION_V1,
    val gridSpec: GridSpec,
    val capturedAtMs: Long,
    val navVersionId: String = "",
    val manifestConsistent: Boolean = true,
    val consistencyFailureReason: String? = null,
    val layers: Map<BlueprintLayerKind, LayerEvidence> = emptyMap(),
    val terrainCells: Map<WorldCell, TerrainCellObservation> = emptyMap(),
    val objects: List<ObservedObjectInstance> = emptyList(),
)

// ============================================================================
// 3. 蓝图协议与导入/绑定模型
// ============================================================================

/**
 * 左闭右开的世界格矩形：`[gx, gx + width) x [gz, gz + height)`。
 * 锚点固定为最小 `(gx, gz)`，宽向东、高向北。
 */
@Serializable
data class GridRect(
    val gx: Int,
    val gz: Int,
    val width: Int,
    val height: Int,
) {
    /** 64 位右开边界，杜绝 `gx + width` / `gz + height` 32 位有符号加法回绕为负值。 */
    val gxMaxExclusiveLong: Long get() = gx.toLong() + width.toLong()
    val gzMaxExclusiveLong: Long get() = gz.toLong() + height.toLong()

    val gxMaxExclusive: Int
        get() = gxMaxExclusiveLong.coerceIn(Int.MIN_VALUE.toLong(), Int.MAX_VALUE.toLong()).toInt()
    val gzMaxExclusive: Int
        get() = gzMaxExclusiveLong.coerceIn(Int.MIN_VALUE.toLong(), Int.MAX_VALUE.toLong()).toInt()

    fun hasPositiveSize(): Boolean = width > 0 && height > 0

    /** 宽高为正且左右/上下右开边界均未超出 32 位 Int 上界。 */
    fun hasValidBounds(): Boolean =
        hasPositiveSize() &&
            gxMaxExclusiveLong <= Int.MAX_VALUE.toLong() &&
            gzMaxExclusiveLong <= Int.MAX_VALUE.toLong()

    /** 64 位精确面积（非法尺寸返回 0L，杜绝 32 位乘法溢出）。 */
    fun areaLong(): Long = if (hasPositiveSize()) width.toLong() * height.toLong() else 0L

    fun contains(cell: WorldCell): Boolean {
        if (!hasPositiveSize()) return false
        val x = cell.gx.toLong()
        val z = cell.gz.toLong()
        return x >= gx.toLong() && x < gxMaxExclusiveLong &&
            z >= gz.toLong() && z < gzMaxExclusiveLong
    }

    fun intersects(other: GridRect): Boolean {
        if (!hasPositiveSize() || !other.hasPositiveSize()) return false
        return gx.toLong() < other.gxMaxExclusiveLong &&
            gxMaxExclusiveLong > other.gx.toLong() &&
            gz.toLong() < other.gzMaxExclusiveLong &&
            gzMaxExclusiveLong > other.gz.toLong()
    }

    /**
     * 按确定性顺序（先 gz 后 gx）枚举覆盖的全部世界格。
     * 拒绝 32 位边界溢出或面积超过 [maxCells] 的矩形，防止静默返回空集或 OOM。
     */
    fun cells(maxCells: Int = BlueprintContractConstants.MAX_TOTAL_BLUEPRINT_CELLS): List<WorldCell> {
        if (!hasPositiveSize()) return emptyList()
        require(hasValidBounds()) {
            "GridRect bounds overflow 32-bit Int: gx=$gx, width=$width, gz=$gz, height=$height"
        }
        val area = areaLong()
        require(area <= maxCells.toLong()) {
            "GridRect area $area exceeds safe enumeration limit ($maxCells)"
        }
        val result = ArrayList<WorldCell>(area.toInt())
        val maxX = gxMaxExclusiveLong
        val maxZ = gzMaxExclusiveLong
        var z = gz.toLong()
        while (z < maxZ) {
            var x = gx.toLong()
            while (x < maxX) {
                result += WorldCell(gx = x.toInt(), gz = z.toInt())
                x++
            }
            z++
        }
        return result
    }

    companion object {
        /**
         * 以纯 64 位坐标扫描线计算一组轴对齐左闭右开矩形的精确去重并集面积（零逐格分配，O(K^2 log K)），
         * 避免对大面积保护区展开 `Set<WorldCell>` 造成 OOM/DoS。
         */
        fun unionAreaLong(rects: List<GridRect>): Long {
            val valid = rects.filter { it.hasPositiveSize() }
            if (valid.isEmpty()) return 0L
            val xs = valid.flatMap { listOf(it.gx.toLong(), it.gxMaxExclusiveLong) }.distinct().sorted()
            if (xs.size < 2) return 0L
            var total = 0L
            val zIntervals = ArrayList<Pair<Long, Long>>(valid.size)
            for (i in 0 until xs.lastIndex) {
                val x0 = xs[i]
                val x1 = xs[i + 1]
                val dx = x1 - x0
                if (dx <= 0L) continue
                zIntervals.clear()
                for (r in valid) {
                    if (r.gx.toLong() <= x0 && r.gxMaxExclusiveLong >= x1) {
                        zIntervals += r.gz.toLong() to r.gzMaxExclusiveLong
                    }
                }
                if (zIntervals.isEmpty()) continue
                zIntervals.sortWith(compareBy<Pair<Long, Long>> { it.first }.thenBy { it.second })
                var curStart = zIntervals[0].first
                var curEnd = zIntervals[0].second
                var coveredZ = 0L
                for (j in 1 until zIntervals.size) {
                    val (s, e) = zIntervals[j]
                    if (s <= curEnd) {
                        if (e > curEnd) curEnd = e
                    } else {
                        coveredZ += (curEnd - curStart)
                        curStart = s
                        curEnd = e
                    }
                }
                coveredZ += (curEnd - curStart)
                if (coveredZ > 0L) {
                    val strip = if (dx > Long.MAX_VALUE / coveredZ) Long.MAX_VALUE else dx * coveredZ
                    total = if (strip >= Long.MAX_VALUE - total) Long.MAX_VALUE else total + strip
                }
            }
            return total
        }
    }
}

/**
 * 蓝图目标声明属性集。
 * 所有字段默认为 `null`，严格遵守 `defaultPolicy = "KEEP"`：未声明字段保持原状，
 * 严禁把 `waterPresent == null` 解释为填平（`false`）。
 */
@Serializable
data class BlueprintTargetSet(
    val buildLevel: Int? = null,
    val waterPresent: Boolean? = null,
    val terrainTag: String? = null,
    val catalogId: String? = null,
    val rotationDeg: Int? = null,
    val materialId: String? = null,
    val colorId: String? = null,
    val stampId: String? = null,
    val brushSize: Int? = null,
    val extraAttributes: Map<String, String>? = null,
) {
    fun hasDeclaredProperty(): Boolean =
        buildLevel != null ||
            waterPresent != null ||
            terrainTag != null ||
            catalogId != null ||
            rotationDeg != null ||
            !materialId.isNullOrBlank() ||
            !colorId.isNullOrBlank() ||
            !stampId.isNullOrBlank() ||
            brushSize != null ||
            !extraAttributes.isNullOrEmpty()

    /** 返回水体策略描述，确保缺省始终为 `KEEP` 而非填平。 */
    fun waterPolicyDescription(): String = when (waterPresent) {
        null -> BlueprintContractConstants.DEFAULT_POLICY_KEEP
        true -> "SET_WATER_PRESENT"
        false -> "SET_WATER_ABSENT"
    }

    /** 检查两个目标属性集合在同一格上是否存在显式声明冲突。 */
    fun conflictsWith(other: BlueprintTargetSet): Boolean {
        if (buildLevel != null && other.buildLevel != null && buildLevel != other.buildLevel) return true
        if (waterPresent != null && other.waterPresent != null && waterPresent != other.waterPresent) return true
        if (terrainTag != null && other.terrainTag != null && terrainTag != other.terrainTag) return true
        if (catalogId != null && other.catalogId != null && catalogId != other.catalogId) return true
        if (rotationDeg != null && other.rotationDeg != null && rotationDeg != other.rotationDeg) return true
        if (materialId != null && other.materialId != null && materialId != other.materialId) return true
        if (colorId != null && other.colorId != null && colorId != other.colorId) return true
        if (stampId != null && other.stampId != null && stampId != other.stampId) return true
        if (brushSize != null && other.brushSize != null && brushSize != other.brushSize) return true
        val leftExtra = extraAttributes.orEmpty()
        val rightExtra = other.extraAttributes.orEmpty()
        for ((k, v) in leftExtra) {
            val otherVal = rightExtra[k]
            if (otherVal != null && otherVal != v) return true
        }
        return false
    }
}

/**
 * 蓝图单个目标条目，对齐文档 03 最小目标 JSON 格式。
 * 物件支持显式 `pivotOffsetGx`/`pivotOffsetGz` 与 `footprintOffsets`，不靠包围盒左上角猜摆放支点。
 */
@Serializable
data class BlueprintTarget(
    val id: String,
    val kind: String,
    val gx: Int,
    val gz: Int,
    val width: Int,
    val height: Int,
    val set: BlueprintTargetSet,
    val dependsOn: List<String> = emptyList(),
    val pivotOffsetGx: Int? = null,
    val pivotOffsetGz: Int? = null,
    val footprintOffsets: List<WorldCell>? = null,
) {
    fun boundingRect(): GridRect = GridRect(gx = gx, gz = gz, width = width, height = height)

    /** 检查包围盒以及（如有）支点加占地偏移坐标均未发生 32 位有符号整数溢出。 */
    fun hasValidFootprintCoords(): Boolean {
        if (!boundingRect().hasValidBounds()) return false
        val offsets = footprintOffsets
        if (!offsets.isNullOrEmpty()) {
            val pivotX = gx.toLong() + (pivotOffsetGx ?: 0).toLong()
            val pivotZ = gz.toLong() + (pivotOffsetGz ?: 0).toLong()
            if (pivotX !in Int.MIN_VALUE.toLong()..Int.MAX_VALUE.toLong() ||
                pivotZ !in Int.MIN_VALUE.toLong()..Int.MAX_VALUE.toLong()
            ) {
                return false
            }
            for (off in offsets) {
                val cx = pivotX + off.gx.toLong()
                val cz = pivotZ + off.gz.toLong()
                if (cx !in Int.MIN_VALUE.toLong()..Int.MAX_VALUE.toLong() ||
                    cz !in Int.MIN_VALUE.toLong()..Int.MAX_VALUE.toLong()
                ) {
                    return false
                }
            }
        }
        return true
    }

    /** 展开前估算目标占格数（64 位无溢出），供校验器在分配单元格列表前先截断超限输入。 */
    fun estimatedCellCountLong(): Long {
        val offsets = footprintOffsets
        return if (!offsets.isNullOrEmpty()) offsets.size.toLong() else boundingRect().areaLong()
    }

    /** 计算该目标实际占用的世界格集合（左闭右开或显式占地偏移）。 */
    fun footprintCells(): List<WorldCell> {
        val offsets = footprintOffsets
        if (!offsets.isNullOrEmpty()) {
            require(hasValidFootprintCoords()) {
                "BlueprintTarget $id footprint coordinates overflow 32-bit Int"
            }
            val pivotX = gx.toLong() + (pivotOffsetGx ?: 0).toLong()
            val pivotZ = gz.toLong() + (pivotOffsetGz ?: 0).toLong()
            return offsets.map {
                WorldCell(gx = (pivotX + it.gx.toLong()).toInt(), gz = (pivotZ + it.gz.toLong()).toInt())
            }.distinct()
        }
        return boundingRect().cells()
    }
}

/**
 * 可分享蓝图文档（纯世界格目标定义，严禁混入本机 `ExecutionJournal` 或单岛运行时状态）。
 */
@Serializable
data class BlueprintDocument(
    val schemaVersion: Int,
    val blueprintId: String,
    val revision: Int,
    val templateMapKey: String,
    val coordinateVersion: String,
    val metersPerCell: Double,
    val scope: List<GridRect>,
    @SerialName("protected")
    val protectedZones: List<GridRect> = emptyList(),
    val defaultPolicy: String = BlueprintContractConstants.DEFAULT_POLICY_KEEP,
    val targets: List<BlueprintTarget>,
) {
    fun isInScope(cell: WorldCell): Boolean = scope.any { it.contains(cell) }
    fun isInProtectedZone(cell: WorldCell): Boolean = protectedZones.any { it.contains(cell) }
}

/**
 * 显式岛屿绑定记录。
 * 即使两座岛拥有相同 `templateMapKey`，也必须通过 `islandInstanceId` 与 `accountKey` 显式绑定，
 * 严禁静默跨岛或跨账号套用。
 */
@Serializable
data class IslandBlueprintBinding(
    val accountKey: String,
    val islandInstanceId: String,
    val templateMapKey: String,
    val blueprintId: String,
    val revision: Int,
    val boundAtMs: Long,
)

@Serializable
enum class BlueprintValidationErrorCode {
    UNSUPPORTED_SCHEMA_VERSION,
    UNSUPPORTED_COORDINATE_VERSION,
    INVALID_DEFAULT_POLICY,
    INVALID_IDENTIFIER,
    INVALID_METERS_PER_CELL,
    EMPTY_SCOPE,
    INVALID_RECT_DIMENSIONS,
    COORDINATE_OUT_OF_BOUNDS,
    DUPLICATE_TARGET_ID,
    UNSUPPORTED_TARGET_KIND,
    EMPTY_TARGET_PROPERTIES,
    INVALID_TARGET_PROPERTY_FOR_KIND,
    TARGET_OUTSIDE_SCOPE,
    PROTECTED_ZONE_CONFLICT,
    CONFLICTING_TARGET_OVERLAP,
    UNKNOWN_DEPENDENCY,
    SELF_DEPENDENCY,
    DEPENDENCY_CYCLE,
    UNBOUND_ISLAND,
    ACCOUNT_BINDING_MISMATCH,
    ISLAND_BINDING_MISMATCH,
    TEMPLATE_MISMATCH,
    BLUEPRINT_BINDING_MISMATCH,
}
