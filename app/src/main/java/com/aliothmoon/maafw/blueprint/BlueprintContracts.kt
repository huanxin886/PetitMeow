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
        require(metersPerCell.isFinite() && metersPerCell > 0.0) {
            "GridSpec.metersPerCell must be finite and positive, got $metersPerCell"
        }
        require(coordinateVersion == BlueprintContractConstants.COORDINATE_VERSION_V1) {
            "Unsupported GridSpec.coordinateVersion: $coordinateVersion"
        }
    }

    val gxMaxExclusive: Int get() = gxMin + width
    val gzMaxExclusive: Int get() = gzMin + height

    fun containsWorldCell(cell: WorldCell): Boolean =
        cell.gx in gxMin until gxMaxExclusive && cell.gz in gzMin until gzMaxExclusive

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
    val gxMaxExclusive: Int get() = gx + width
    val gzMaxExclusive: Int get() = gz + height

    fun hasPositiveSize(): Boolean = width > 0 && height > 0

    fun contains(cell: WorldCell): Boolean =
        hasPositiveSize() && cell.gx in gx until gxMaxExclusive && cell.gz in gz until gzMaxExclusive

    fun intersects(other: GridRect): Boolean {
        if (!hasPositiveSize() || !other.hasPositiveSize()) return false
        return gx < other.gxMaxExclusive &&
            gxMaxExclusive > other.gx &&
            gz < other.gzMaxExclusive &&
            gzMaxExclusive > other.gz
    }

    /** 按确定性顺序（先 gz 后 gx）枚举覆盖的全部世界格。 */
    fun cells(): List<WorldCell> {
        if (!hasPositiveSize()) return emptyList()
        val result = ArrayList<WorldCell>(width * height)
        for (z in gz until gzMaxExclusive) {
            for (x in gx until gxMaxExclusive) {
                result += WorldCell(gx = x, gz = z)
            }
        }
        return result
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
    val extraAttributes: Map<String, String>? = null,
) {
    fun hasDeclaredProperty(): Boolean =
        buildLevel != null ||
            waterPresent != null ||
            terrainTag != null ||
            catalogId != null ||
            rotationDeg != null ||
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

    /** 计算该目标实际占用的世界格集合（左闭右开或显式占地偏移）。 */
    fun footprintCells(): List<WorldCell> {
        val offsets = footprintOffsets
        if (!offsets.isNullOrEmpty()) {
            val pivotX = gx + (pivotOffsetGx ?: 0)
            val pivotZ = gz + (pivotOffsetGz ?: 0)
            return offsets.map { WorldCell(gx = pivotX + it.gx, gz = pivotZ + it.gz) }.distinct()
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
