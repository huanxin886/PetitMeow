package com.aliothmoon.maafw.blueprint

import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlin.math.abs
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
// 3. 蓝图协议与导入/绑定校验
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

@Serializable
data class BlueprintValidationIssue(
    val code: BlueprintValidationErrorCode,
    val message: String,
    val targetId: String? = null,
)

@Serializable
data class BlueprintValidationResult(
    val valid: Boolean,
    val issues: List<BlueprintValidationIssue> = emptyList(),
    val topologicalOrder: List<String> = emptyList(),
)

/** 蓝图导入、几何范围、保护区、依赖环（Kahn 拓扑排序）与显式岛屿绑定校验器。 */
object BlueprintValidator {
    private val supportedTargetKinds = setOf(
        BlueprintContractConstants.TARGET_KIND_TERRAIN,
        BlueprintContractConstants.TARGET_KIND_OBJECT,
    )

    fun validate(
        blueprint: BlueprintDocument,
        gridSpec: GridSpec? = null,
    ): BlueprintValidationResult {
        val issues = mutableListOf<BlueprintValidationIssue>()

        if (blueprint.schemaVersion != BlueprintContractConstants.SCHEMA_VERSION) {
            issues += BlueprintValidationIssue(
                code = BlueprintValidationErrorCode.UNSUPPORTED_SCHEMA_VERSION,
                message = "Unsupported blueprint schemaVersion=${blueprint.schemaVersion}; expected ${BlueprintContractConstants.SCHEMA_VERSION}",
            )
        }
        if (blueprint.coordinateVersion != BlueprintContractConstants.COORDINATE_VERSION_V1) {
            issues += BlueprintValidationIssue(
                code = BlueprintValidationErrorCode.UNSUPPORTED_COORDINATE_VERSION,
                message = "Unsupported coordinateVersion=${blueprint.coordinateVersion}; expected ${BlueprintContractConstants.COORDINATE_VERSION_V1}",
            )
        }
        if (blueprint.defaultPolicy != BlueprintContractConstants.DEFAULT_POLICY_KEEP) {
            issues += BlueprintValidationIssue(
                code = BlueprintValidationErrorCode.INVALID_DEFAULT_POLICY,
                message = "defaultPolicy must be ${BlueprintContractConstants.DEFAULT_POLICY_KEEP} (clearing unspecified regions is forbidden); got ${blueprint.defaultPolicy}",
            )
        }
        if (blueprint.blueprintId.isBlank() || blueprint.templateMapKey.isBlank() || blueprint.revision <= 0) {
            issues += BlueprintValidationIssue(
                code = BlueprintValidationErrorCode.INVALID_IDENTIFIER,
                message = "blueprintId/templateMapKey must not be blank and revision must be > 0",
            )
        }
        if (!blueprint.metersPerCell.isFinite() || blueprint.metersPerCell <= 0.0) {
            issues += BlueprintValidationIssue(
                code = BlueprintValidationErrorCode.INVALID_METERS_PER_CELL,
                message = "metersPerCell must be finite and positive; got ${blueprint.metersPerCell}",
            )
        } else if (gridSpec != null && abs(blueprint.metersPerCell - gridSpec.metersPerCell) > 1e-9) {
            issues += BlueprintValidationIssue(
                code = BlueprintValidationErrorCode.INVALID_METERS_PER_CELL,
                message = "Blueprint metersPerCell=${blueprint.metersPerCell} does not match snapshot gridSpec=${gridSpec.metersPerCell}",
            )
        }

        if (blueprint.scope.isEmpty()) {
            issues += BlueprintValidationIssue(
                code = BlueprintValidationErrorCode.EMPTY_SCOPE,
                message = "Blueprint scope must not be empty",
            )
        }

        blueprint.scope.forEachIndexed { idx, rect ->
            validateRect(rect, "scope[$idx]", gridSpec, issues, targetId = null)
        }
        blueprint.protectedZones.forEachIndexed { idx, rect ->
            validateRect(rect, "protected[$idx]", gridSpec, issues, targetId = null)
        }

        val targetsById = LinkedHashMap<String, BlueprintTarget>()
        val terrainClaimTracker = BlueprintValidationGates.TerrainCellClaimTracker()
        val claimedObjectCells = HashMap<WorldCell, String>()

        for (target in blueprint.targets) {
            if (target.id.isBlank()) {
                issues += BlueprintValidationIssue(
                    code = BlueprintValidationErrorCode.INVALID_IDENTIFIER,
                    message = "Target id must not be blank",
                )
            } else if (targetsById.put(target.id, target) != null) {
                issues += BlueprintValidationIssue(
                    code = BlueprintValidationErrorCode.DUPLICATE_TARGET_ID,
                    message = "Duplicate target id=${target.id}",
                    targetId = target.id,
                )
            }

            if (target.kind !in supportedTargetKinds) {
                issues += BlueprintValidationIssue(
                    code = BlueprintValidationErrorCode.UNSUPPORTED_TARGET_KIND,
                    message = "Unsupported target kind=${target.kind}",
                    targetId = target.id,
                )
            }
            if (!target.set.hasDeclaredProperty()) {
                issues += BlueprintValidationIssue(
                    code = BlueprintValidationErrorCode.EMPTY_TARGET_PROPERTIES,
                    message = "Target ${target.id} must declare at least one set property",
                    targetId = target.id,
                )
            } else {
                BlueprintValidationGates.validateTargetPropertiesForKind(target, issues)
            }

            val rect = target.boundingRect()
            if (!rect.hasPositiveSize()) {
                issues += BlueprintValidationIssue(
                    code = BlueprintValidationErrorCode.INVALID_RECT_DIMENSIONS,
                    message = "Target ${target.id} has invalid dimensions: width=${target.width}, height=${target.height}",
                    targetId = target.id,
                )
                continue
            }

            val cells = target.footprintCells()
            var outOfBoundsReported = false
            var outsideScopeReported = false
            var protectedConflictReported = false

            for (cell in cells) {
                if (gridSpec != null && !gridSpec.containsWorldCell(cell) && !outOfBoundsReported) {
                    outOfBoundsReported = true
                    issues += BlueprintValidationIssue(
                        code = BlueprintValidationErrorCode.COORDINATE_OUT_OF_BOUNDS,
                        message = "Target ${target.id} contains out-of-bounds cell (${cell.gx}, ${cell.gz})",
                        targetId = target.id,
                    )
                }
                if (blueprint.scope.isNotEmpty() && !blueprint.isInScope(cell) && !outsideScopeReported) {
                    outsideScopeReported = true
                    issues += BlueprintValidationIssue(
                        code = BlueprintValidationErrorCode.TARGET_OUTSIDE_SCOPE,
                        message = "Target ${target.id} cell (${cell.gx}, ${cell.gz}) lies outside blueprint scope",
                        targetId = target.id,
                    )
                }
                if (blueprint.isInProtectedZone(cell) && !protectedConflictReported) {
                    protectedConflictReported = true
                    issues += BlueprintValidationIssue(
                        code = BlueprintValidationErrorCode.PROTECTED_ZONE_CONFLICT,
                        message = "Target ${target.id} overlaps protected zone at (${cell.gx}, ${cell.gz})",
                        targetId = target.id,
                    )
                }
                if (target.kind == BlueprintContractConstants.TARGET_KIND_TERRAIN) {
                    terrainClaimTracker.checkAndRecord(cell, target.id, target.set, issues)
                } else if (target.kind == BlueprintContractConstants.TARGET_KIND_OBJECT) {
                    val prevObj = claimedObjectCells.putIfAbsent(cell, target.id)
                    if (prevObj != null && prevObj != target.id) {
                        issues += BlueprintValidationIssue(
                            code = BlueprintValidationErrorCode.CONFLICTING_TARGET_OVERLAP,
                            message = "Object target ${target.id} overlaps footprint of $prevObj at (${cell.gx}, ${cell.gz})",
                            targetId = target.id,
                        )
                    }
                }
            }
        }

        val topoOrder = validateDependenciesKahn(blueprint.targets, targetsById, issues)
        return BlueprintValidationResult(
            valid = issues.isEmpty(),
            issues = issues,
            topologicalOrder = if (issues.none { it.code == BlueprintValidationErrorCode.DEPENDENCY_CYCLE }) {
                topoOrder
            } else {
                emptyList()
            },
        )
    }

    /** 校验蓝图与当前岛屿快照的显式绑定，同模板不同岛或跨账号必须硬拒绝。 */
    fun validateBinding(
        blueprint: BlueprintDocument,
        binding: IslandBlueprintBinding?,
        snapshot: BlueprintWorldSnapshot,
    ): BlueprintValidationResult {
        val issues = mutableListOf<BlueprintValidationIssue>()
        if (binding == null) {
            issues += BlueprintValidationIssue(
                code = BlueprintValidationErrorCode.UNBOUND_ISLAND,
                message = "Blueprint is not explicitly bound to islandInstanceId=${snapshot.islandInstanceId}; silent apply is forbidden",
            )
            return BlueprintValidationResult(valid = false, issues = issues)
        }
        if (blueprint.templateMapKey != snapshot.templateMapKey || binding.templateMapKey != blueprint.templateMapKey) {
            issues += BlueprintValidationIssue(
                code = BlueprintValidationErrorCode.TEMPLATE_MISMATCH,
                message = "Template mismatch: blueprint=${blueprint.templateMapKey}, binding=${binding.templateMapKey}, snapshot=${snapshot.templateMapKey}",
            )
        }
        if (binding.accountKey.isBlank() || snapshot.accountKey.isBlank() || binding.accountKey != snapshot.accountKey) {
            issues += BlueprintValidationIssue(
                code = BlueprintValidationErrorCode.ACCOUNT_BINDING_MISMATCH,
                message = "Account isolation key mismatch: binding=${binding.accountKey}, snapshot=${snapshot.accountKey}",
            )
        }
        if (binding.islandInstanceId.isBlank() || snapshot.islandInstanceId.isBlank() || binding.islandInstanceId != snapshot.islandInstanceId) {
            issues += BlueprintValidationIssue(
                code = BlueprintValidationErrorCode.ISLAND_BINDING_MISMATCH,
                message = "Silent cross-island apply on same template is forbidden: bindingIsland=${binding.islandInstanceId}, snapshotIsland=${snapshot.islandInstanceId}",
            )
        }
        if (binding.blueprintId != blueprint.blueprintId || binding.revision != blueprint.revision) {
            issues += BlueprintValidationIssue(
                code = BlueprintValidationErrorCode.BLUEPRINT_BINDING_MISMATCH,
                message = "Bound blueprint revision mismatch: binding=${binding.blueprintId}@r${binding.revision}, blueprint=${blueprint.blueprintId}@r${blueprint.revision}",
            )
        }
        return BlueprintValidationResult(valid = issues.isEmpty(), issues = issues)
    }

    private fun validateRect(
        rect: GridRect,
        label: String,
        gridSpec: GridSpec?,
        issues: MutableList<BlueprintValidationIssue>,
        targetId: String?,
    ) {
        if (!rect.hasPositiveSize()) {
            issues += BlueprintValidationIssue(
                code = BlueprintValidationErrorCode.INVALID_RECT_DIMENSIONS,
                message = "$label has invalid dimensions: width=${rect.width}, height=${rect.height}",
                targetId = targetId,
            )
            return
        }
        if (gridSpec != null) {
            val outOfBounds = rect.gx < gridSpec.gxMin ||
                rect.gz < gridSpec.gzMin ||
                rect.gxMaxExclusive > gridSpec.gxMaxExclusive ||
                rect.gzMaxExclusive > gridSpec.gzMaxExclusive
            if (outOfBounds) {
                issues += BlueprintValidationIssue(
                    code = BlueprintValidationErrorCode.COORDINATE_OUT_OF_BOUNDS,
                    message = "$label range [${rect.gx}, ${rect.gxMaxExclusive})x[${rect.gz}, ${rect.gzMaxExclusive}) exceeds snapshot grid",
                    targetId = targetId,
                )
            }
        }
    }

    private fun validateDependenciesKahn(
        targets: List<BlueprintTarget>,
        targetsById: Map<String, BlueprintTarget>,
        issues: MutableList<BlueprintValidationIssue>,
    ): List<String> {
        val inDegree = LinkedHashMap<String, Int>(targetsById.size)
        val dependents = LinkedHashMap<String, MutableList<String>>(targetsById.size)
        for (id in targetsById.keys) {
            inDegree[id] = 0
            dependents[id] = mutableListOf()
        }

        for (target in targets) {
            if (target.id.isBlank()) continue
            val seenDeps = HashSet<String>()
            for (dep in target.dependsOn) {
                if (dep == target.id) {
                    issues += BlueprintValidationIssue(
                        code = BlueprintValidationErrorCode.SELF_DEPENDENCY,
                        message = "Target ${target.id} depends on itself",
                        targetId = target.id,
                    )
                    continue
                }
                if (dep !in targetsById) {
                    issues += BlueprintValidationIssue(
                        code = BlueprintValidationErrorCode.UNKNOWN_DEPENDENCY,
                        message = "Target ${target.id} depends on unknown target $dep",
                        targetId = target.id,
                    )
                    continue
                }
                if (seenDeps.add(dep)) {
                    dependents.getValue(dep) += target.id
                    inDegree[target.id] = inDegree.getValue(target.id) + 1
                }
            }
        }

        val queue = ArrayDeque<String>()
        for ((id, deg) in inDegree) {
            if (deg == 0) queue.addLast(id)
        }
        val order = ArrayList<String>(targetsById.size)
        while (queue.isNotEmpty()) {
            val current = queue.removeFirst()
            order += current
            for (next in dependents.getValue(current)) {
                val updated = inDegree.getValue(next) - 1
                inDegree[next] = updated
                if (updated == 0) queue.addLast(next)
            }
        }

        if (order.size < targetsById.size) {
            val cycleNodes = inDegree.filterValues { it > 0 }.keys.sorted()
            issues += BlueprintValidationIssue(
                code = BlueprintValidationErrorCode.DEPENDENCY_CYCLE,
                message = "Dependency cycle detected among targets: ${cycleNodes.joinToString(", ")}",
                targetId = cycleNodes.firstOrNull(),
            )
        }
        return order
    }
}

// ============================================================================
// 4. 本机执行防重日志：ExecutionJournal
// ============================================================================

/**
 * 本机逻辑操作幂等键：5 维联合唯一标识一次施工步骤。
 * 独立于可分享 `BlueprintDocument` 存储，绝不写入蓝图分享文件。
 */
@Serializable
data class ExecutionOperationKey(
    val islandInstanceId: String,
    val blueprintId: String,
    val revision: Int,
    val targetId: String,
    val step: Int,
) {
    init {
        require(islandInstanceId.isNotBlank()) { "islandInstanceId must not be blank" }
        require(blueprintId.isNotBlank()) { "blueprintId must not be blank" }
        require(revision > 0) { "revision must be positive" }
        require(targetId.isNotBlank()) { "targetId must not be blank" }
        require(step >= 0) { "step must be non-negative" }
    }

    fun canonicalKey(): String = "$islandInstanceId::$blueprintId::r$revision::$targetId::s$step"
}

@Serializable
enum class JournalSubmissionStatus {
    INTENT_RECORDED,
    SUBMITTED_WAITING_SYNC,
    CONFIRMED_VERIFIED,
    CONFIRMED_BLOCKED,
    CONFIRMED_MISPLACED,
    CONFIRMED_CONFLICT,
    UNCONFIRMED_UNKNOWN,
    CANCELLED_BEFORE_SUBMIT,
}

@Serializable
data class ExecutionJournalEntry(
    val key: ExecutionOperationKey,
    val attemptNumber: Int,
    val requestedAtMs: Long,
    val submissionStatus: JournalSubmissionStatus,
    val observationResult: TargetProgressState? = null,
    val baselineSnapshotId: String = "",
    val observedSnapshotId: String? = null,
    val note: String = "",
)

@Serializable
enum class JournalDenyReason {
    ALREADY_WAITING_SYNC,
    UNCONFIRMED_UNKNOWN_REQUIRES_RECONCILE,
    INTENT_IN_FLIGHT,
    ALREADY_VERIFIED,
    CONFLICT_PAUSED,
    ISLAND_SCOPE_UNCONFIRMED_OPERATION_EXISTS,
}

sealed class JournalSubmissionDecision {
    data class Allowed(val nextAttemptNumber: Int) : JournalSubmissionDecision()

    data class Denied(
        val reasonCode: JournalDenyReason,
        val message: String,
        val blockingEntry: ExecutionJournalEntry,
        val requiresSnapshotReconciliation: Boolean,
    ) : JournalSubmissionDecision()
}

/** `ExecutionJournal` 可持久化快照（独立文件保存，与可分享蓝图分离）。 */
@Serializable
data class ExecutionJournalSnapshot(
    val schemaVersion: Int = BlueprintContractConstants.SCHEMA_VERSION,
    val entries: List<ExecutionJournalEntry> = emptyList(),
)

/**
 * 本机执行防重日志。
 * 核心红线：当同一逻辑操作或同岛同方案存在 `WAITING_SYNC` / `UNKNOWN` / `INTENT_RECORDED` 未确认记录时，
 * 严禁重复提交，必须先刷新全新快照完成对账。
 */
class ExecutionJournal(
    initialEntries: List<ExecutionJournalEntry> = emptyList(),
) {
    private val entries = initialEntries.toMutableList()

    fun snapshot(): ExecutionJournalSnapshot = ExecutionJournalSnapshot(entries = entries.toList())

    fun allEntries(): List<ExecutionJournalEntry> = entries.toList()

    fun entriesForKey(key: ExecutionOperationKey): List<ExecutionJournalEntry> =
        entries.filter { it.key == key }

    fun latestEntryForKey(key: ExecutionOperationKey): ExecutionJournalEntry? =
        entries.lastOrNull { it.key == key }

    fun latestEntryForTarget(
        islandInstanceId: String,
        blueprintId: String,
        revision: Int,
        targetId: String,
    ): ExecutionJournalEntry? = entries.lastOrNull {
        it.key.islandInstanceId == islandInstanceId &&
            it.key.blueprintId == blueprintId &&
            it.key.revision == revision &&
            it.key.targetId == targetId
    }

    /** 检查某岛屿/方案版本下是否存在未确认的在途/等待同步/未知操作。 */
    fun findUnconfirmedEntry(
        islandInstanceId: String,
        blueprintId: String,
        revision: Int,
    ): ExecutionJournalEntry? {
        val latestByKey = LinkedHashMap<ExecutionOperationKey, ExecutionJournalEntry>()
        for (entry in entries) {
            if (entry.key.islandInstanceId == islandInstanceId &&
                entry.key.blueprintId == blueprintId &&
                entry.key.revision == revision
            ) {
                latestByKey[entry.key] = entry
            }
        }
        return latestByKey.values.firstOrNull { it.isUnconfirmed() }
    }

    /** 提交前防重守卫。 */
    fun canSubmit(key: ExecutionOperationKey): JournalSubmissionDecision {
        val history = entriesForKey(key)
        val latest = history.lastOrNull()
        if (latest != null) {
            when {
                latest.submissionStatus == JournalSubmissionStatus.SUBMITTED_WAITING_SYNC ||
                    latest.observationResult == TargetProgressState.WAITING_SYNC ->
                    return JournalSubmissionDecision.Denied(
                        reasonCode = JournalDenyReason.ALREADY_WAITING_SYNC,
                        message = "Operation ${key.canonicalKey()} is WAITING_SYNC; duplicate submission denied until fresh snapshot reconciliation",
                        blockingEntry = latest,
                        requiresSnapshotReconciliation = true,
                    )

                latest.submissionStatus == JournalSubmissionStatus.UNCONFIRMED_UNKNOWN ||
                    latest.observationResult == TargetProgressState.UNKNOWN ->
                    return JournalSubmissionDecision.Denied(
                        reasonCode = JournalDenyReason.UNCONFIRMED_UNKNOWN_REQUIRES_RECONCILE,
                        message = "Operation ${key.canonicalKey()} has UNCONFIRMED UNKNOWN outcome; blind retry denied until fresh snapshot reconciliation",
                        blockingEntry = latest,
                        requiresSnapshotReconciliation = true,
                    )

                latest.submissionStatus == JournalSubmissionStatus.INTENT_RECORDED ->
                    return JournalSubmissionDecision.Denied(
                        reasonCode = JournalDenyReason.INTENT_IN_FLIGHT,
                        message = "Operation ${key.canonicalKey()} has an in-flight intent record; reconcile or cancel before retrying",
                        blockingEntry = latest,
                        requiresSnapshotReconciliation = true,
                    )

                latest.submissionStatus == JournalSubmissionStatus.CONFIRMED_VERIFIED ||
                    latest.observationResult == TargetProgressState.VERIFIED ->
                    return JournalSubmissionDecision.Denied(
                        reasonCode = JournalDenyReason.ALREADY_VERIFIED,
                        message = "Operation ${key.canonicalKey()} is already VERIFIED; duplicate execution denied",
                        blockingEntry = latest,
                        requiresSnapshotReconciliation = false,
                    )

                latest.submissionStatus == JournalSubmissionStatus.CONFIRMED_CONFLICT ||
                    latest.observationResult == TargetProgressState.CONFLICT ->
                    return JournalSubmissionDecision.Denied(
                        reasonCode = JournalDenyReason.CONFLICT_PAUSED,
                        message = "Operation ${key.canonicalKey()} stopped on CONFLICT; replanning required before resuming",
                        blockingEntry = latest,
                        requiresSnapshotReconciliation = true,
                    )
            }
        }

        // 同岛同方案有其他未确认操作时，禁止盲目推进下一步
        val otherUnconfirmed = findUnconfirmedEntry(key.islandInstanceId, key.blueprintId, key.revision)
        if (otherUnconfirmed != null && otherUnconfirmed.key != key) {
            return JournalSubmissionDecision.Denied(
                reasonCode = JournalDenyReason.ISLAND_SCOPE_UNCONFIRMED_OPERATION_EXISTS,
                message = "Island blueprint has unconfirmed operation ${otherUnconfirmed.key.canonicalKey()}; refresh snapshot to reconcile first",
                blockingEntry = otherUnconfirmed,
                requiresSnapshotReconciliation = true,
            )
        }

        return JournalSubmissionDecision.Allowed(nextAttemptNumber = history.size + 1)
    }

    /** 意图先持久化：先过防重守卫，通过后写入 `INTENT_RECORDED`。 */
    fun recordIntent(
        key: ExecutionOperationKey,
        requestedAtMs: Long,
        baselineSnapshotId: String,
        note: String = "",
    ): Result<ExecutionJournalEntry> {
        when (val decision = canSubmit(key)) {
            is JournalSubmissionDecision.Denied ->
                return Result.failure(IllegalStateException(decision.message))

            is JournalSubmissionDecision.Allowed -> {
                val entry = ExecutionJournalEntry(
                    key = key,
                    attemptNumber = decision.nextAttemptNumber,
                    requestedAtMs = requestedAtMs,
                    submissionStatus = JournalSubmissionStatus.INTENT_RECORDED,
                    observationResult = null,
                    baselineSnapshotId = baselineSnapshotId,
                    note = note,
                )
                entries += entry
                return Result.success(entry)
            }
        }
    }

    /** 将已持久化意图推进为 `SUBMITTED_WAITING_SYNC`（最多发送一次提交）。 */
    fun markSubmitted(
        key: ExecutionOperationKey,
        attemptNumber: Int,
        note: String = "",
    ): Result<ExecutionJournalEntry> {
        val idx = entries.indexOfLast { it.key == key && it.attemptNumber == attemptNumber }
        if (idx < 0) return Result.failure(IllegalArgumentException("Intent entry not found: ${key.canonicalKey()}#$attemptNumber"))
        val current = entries[idx]
        if (current.submissionStatus != JournalSubmissionStatus.INTENT_RECORDED) {
            return Result.failure(IllegalStateException("Only INTENT_RECORDED can transition to submitted; current=${current.submissionStatus}"))
        }
        val updated = current.copy(
            submissionStatus = JournalSubmissionStatus.SUBMITTED_WAITING_SYNC,
            observationResult = TargetProgressState.WAITING_SYNC,
            note = note.ifBlank { current.note },
        )
        entries[idx] = updated
        return Result.success(updated)
    }

    /** 提交前主动取消（未发送任何游戏触控）。 */
    fun markCancelledBeforeSubmit(
        key: ExecutionOperationKey,
        attemptNumber: Int,
        note: String = "",
    ): Result<ExecutionJournalEntry> {
        val idx = entries.indexOfLast { it.key == key && it.attemptNumber == attemptNumber }
        if (idx < 0) return Result.failure(IllegalArgumentException("Intent entry not found: ${key.canonicalKey()}#$attemptNumber"))
        val current = entries[idx]
        if (current.submissionStatus != JournalSubmissionStatus.INTENT_RECORDED) {
            return Result.failure(IllegalStateException("Only INTENT_RECORDED can be cancelled before submit; current=${current.submissionStatus}"))
        }
        val updated = current.copy(
            submissionStatus = JournalSubmissionStatus.CANCELLED_BEFORE_SUBMIT,
            observationResult = TargetProgressState.PENDING,
            note = note.ifBlank { current.note },
        )
        entries[idx] = updated
        return Result.success(updated)
    }

    /**
     * 基于新快照对账回写观察结果。
     * 若新快照 ID 与基线相同，不能宣称已独立核实完成（仍保持等待同步或未知）。
     */
    fun recordReconciliation(
        key: ExecutionOperationKey,
        attemptNumber: Int,
        observedSnapshotId: String,
        observationResult: TargetProgressState,
        note: String = "",
    ): Result<ExecutionJournalEntry> {
        val idx = entries.indexOfLast { it.key == key && it.attemptNumber == attemptNumber }
        if (idx < 0) return Result.failure(IllegalArgumentException("Operation entry not found: ${key.canonicalKey()}#$attemptNumber"))
        val current = entries[idx]
        if (observedSnapshotId.isBlank() || observedSnapshotId == current.baselineSnapshotId) {
            return Result.failure(
                IllegalStateException("Reconciliation requires a fresh snapshot ID distinct from baseline; got observedSnapshotId='$observedSnapshotId'"),
            )
        }
        val newStatus = when (observationResult) {
            TargetProgressState.VERIFIED, TargetProgressState.ALREADY_PRESENT -> JournalSubmissionStatus.CONFIRMED_VERIFIED
            TargetProgressState.WAITING_SYNC -> JournalSubmissionStatus.SUBMITTED_WAITING_SYNC
            TargetProgressState.UNKNOWN -> JournalSubmissionStatus.UNCONFIRMED_UNKNOWN
            TargetProgressState.BLOCKED -> JournalSubmissionStatus.CONFIRMED_BLOCKED
            TargetProgressState.MISPLACED -> JournalSubmissionStatus.CONFIRMED_MISPLACED
            TargetProgressState.CONFLICT -> JournalSubmissionStatus.CONFIRMED_CONFLICT
            TargetProgressState.PENDING -> JournalSubmissionStatus.UNCONFIRMED_UNKNOWN
        }
        // 即便刷新了新快照仍未见预期变化，PENDING 也必须标为 UNCONFIRMED_UNKNOWN（禁止盲试第二次）
        val safeObservation = if (observationResult == TargetProgressState.PENDING) {
            TargetProgressState.UNKNOWN
        } else {
            observationResult
        }
        val updated = current.copy(
            submissionStatus = newStatus,
            observationResult = safeObservation,
            observedSnapshotId = observedSnapshotId,
            note = note.ifBlank { current.note },
        )
        entries[idx] = updated
        return Result.success(updated)
    }

    private fun ExecutionJournalEntry.isUnconfirmed(): Boolean =
        submissionStatus == JournalSubmissionStatus.INTENT_RECORDED ||
            submissionStatus == JournalSubmissionStatus.SUBMITTED_WAITING_SYNC ||
            submissionStatus == JournalSubmissionStatus.UNCONFIRMED_UNKNOWN ||
            observationResult == TargetProgressState.WAITING_SYNC ||
            observationResult == TargetProgressState.UNKNOWN
}

// ============================================================================
// 5. 三方差分引擎：ObservationDiffEngine（比较 S0、S1、目标 T）
// ============================================================================

/** 施工进度 8 态，与文档 03 §3 及共享看板冻结契约逐字一致。 */
@Serializable
enum class TargetProgressState {
    ALREADY_PRESENT,
    PENDING,
    UNKNOWN,
    WAITING_SYNC,
    BLOCKED,
    MISPLACED,
    VERIFIED,
    CONFLICT,
}

/** 面向前端/日志的明确错误分类，区分缺层、异步读取、导航切版、跨岛等不同故障。 */
@Serializable
enum class DiffFailureCategory {
    BLUEPRINT_INVALID,
    UNBOUND_ISLAND,
    ISLAND_OR_ACCOUNT_MISMATCH,
    TEMPLATE_MISMATCH,
    COORDINATE_VERSION_MISMATCH,
    SNAPSHOT_INCONSISTENT_ASYNC_READ,
    NAV_VERSION_MISMATCH,
    SNAPSHOT_STALE_OR_REVERSED,
    MISSING_REQUIRED_LAYER,
    INTERPOLATED_OR_UNVERIFIED_DATA,
    PROTECTED_ZONE_CHANGED,
    OUT_OF_SCOPE_UNEXPECTED_CHANGE,
    BASELINE_SATISFIED_REGRESSED,
    AMBIGUOUS_ATTRIBUTION,
}

@Serializable
enum class ConflictKind {
    PROTECTED_ZONE_MODIFIED,
    OUT_OF_SCOPE_MODIFIED,
    BASELINE_SATISFIED_BROKEN,
}

@Serializable
data class UnexpectedChangeConflict(
    val kind: ConflictKind,
    val cell: WorldCell,
    val targetId: String? = null,
    val beforeSummary: String,
    val afterSummary: String,
    val reason: String,
)

@Serializable
data class TerrainCellDiffItem(
    val cell: WorldCell,
    val targetIds: List<String>,
    val state: TargetProgressState,
    val baselineAvailability: LayerAvailability,
    val currentAvailability: LayerAvailability,
    val expectedBuildLevel: Int? = null,
    val baselineBuildLevel: Int? = null,
    val currentBuildLevel: Int? = null,
    val reason: String,
    val evidenceId: String = "",
)

@Serializable
data class ObjectTargetDiffItem(
    val targetId: String,
    val expectedAnchor: WorldCell,
    val expectedFootprint: List<WorldCell>,
    val state: TargetProgressState,
    val footprintConfirmed: Boolean = false,
    val modelPendingVerification: Boolean = false,
    val matchedInstanceId: String? = null,
    val misplacedDeltaGx: Int? = null,
    val misplacedDeltaGz: Int? = null,
    val reason: String,
)

/**
 * 进度双口径计数器：
 * - 目标满足率 = `(ALREADY_PRESENT + VERIFIED) / totalTargets`，分母严格保留 `UNKNOWN`。
 * - 本轮已核实操作 = 仅计本轮有确切归因的 `VERIFIED`（不含 `ALREADY_PRESENT`）。
 */
@Serializable
data class ProgressCounters(
    val totalTargets: Int,
    val alreadyPresentCount: Int,
    val verifiedCount: Int,
    val pendingCount: Int,
    val unknownCount: Int,
    val waitingSyncCount: Int,
    val blockedCount: Int,
    val misplacedCount: Int,
    val conflictCount: Int,
) {
    val satisfiedCount: Int get() = alreadyPresentCount + verifiedCount

    val satisfactionRate: Double
        get() = if (totalTargets == 0) 0.0 else satisfiedCount.toDouble() / totalTargets.toDouble()

    /** 本轮已核实操作数：仅计本轮确切归因的 VERIFIED。 */
    val verifiedInCurrentRoundCount: Int get() = verifiedCount

    companion object {
        fun fromStates(states: Iterable<TargetProgressState>): ProgressCounters {
            var total = 0
            var alreadyPresent = 0
            var verified = 0
            var pending = 0
            var unknown = 0
            var waitingSync = 0
            var blocked = 0
            var misplaced = 0
            var conflict = 0
            for (state in states) {
                total++
                when (state) {
                    TargetProgressState.ALREADY_PRESENT -> alreadyPresent++
                    TargetProgressState.VERIFIED -> verified++
                    TargetProgressState.PENDING -> pending++
                    TargetProgressState.UNKNOWN -> unknown++
                    TargetProgressState.WAITING_SYNC -> waitingSync++
                    TargetProgressState.BLOCKED -> blocked++
                    TargetProgressState.MISPLACED -> misplaced++
                    TargetProgressState.CONFLICT -> conflict++
                }
            }
            return ProgressCounters(
                totalTargets = total,
                alreadyPresentCount = alreadyPresent,
                verifiedCount = verified,
                pendingCount = pending,
                unknownCount = unknown,
                waitingSyncCount = waitingSync,
                blockedCount = blocked,
                misplacedCount = misplaced,
                conflictCount = conflict,
            )
        }
    }
}

/** 三方差分完整输出报告（地形与物件分列计数，冲突暂停绝不抹去已核实分项）。 */
@Serializable
data class ObservationDiffReport(
    val blueprintId: String,
    val revision: Int,
    val baselineSnapshotId: String,
    val currentSnapshotId: String,
    val executionPaused: Boolean,
    val pauseReasons: List<String>,
    val failureCategories: Set<DiffFailureCategory>,
    val terrainProgress: ProgressCounters,
    val objectProgress: ProgressCounters,
    val terrainCellDiffs: List<TerrainCellDiffItem>,
    val objectTargetDiffs: List<ObjectTargetDiffItem>,
    val conflicts: List<UnexpectedChangeConflict>,
    val actionablePendingTargetIds: List<String>,
    val actionablePendingCells: List<WorldCell>,
) {
    /** 无前置阻断且无冲突时才允许继续规划下一步操作。 */
    val canProceedExecution: Boolean get() = !executionPaused
}

/**
 * 三方差分引擎：同时比较施工前 `S0`、施工后 `S1` 与目标 `T`。
 *
 * 严格遵循文档 03 §3 差分次序：
 * 1. 前置一致性核对（账号、岛屿绑定、模板、坐标版本、蓝图合法性、快照新鲜度、异步读一致性、导航版本）；
 * 2. 保护区与作用区外意外变化检测（`CONFLICT` 优先阻断执行但绝不抹去已核实项）；
 * 3. 地形按目标格去重评估（缺失/插值永不判已满足或发补做）；
 * 4. 物件按实例评估（区分“位置已确认，型号待核实”、偏位 `MISPLACED` 与多候选歧义拒绝）；
 * 5. 生成双口径统计与依赖就绪的 `actionablePending` 清单。
 */
object ObservationDiffEngine {

    private enum class MatchOutcome {
        SATISFIED,
        NOT_SATISFIED,
        INDETERMINATE,
    }

    private data class MatchDetail(
        val outcome: MatchOutcome,
        val reason: String,
    )

    fun evaluate(
        blueprint: BlueprintDocument,
        binding: IslandBlueprintBinding?,
        baseline: BlueprintWorldSnapshot,
        current: BlueprintWorldSnapshot,
        journal: ExecutionJournal? = null,
        expectedNavVersionId: String? = null,
        allowNavVersionChange: Boolean = false,
        strictUnknownBaseline: Boolean = false,
    ): ObservationDiffReport {
        val pauseReasons = mutableListOf<String>()
        val failureCategories = LinkedHashSet<DiffFailureCategory>()

        // 1. 前置校验：蓝图结构、绑定关系、快照身份与新鲜度、异步一致性、导航版本
        val blueprintValidation = BlueprintValidator.validate(blueprint, current.gridSpec)
        if (!blueprintValidation.valid) {
            failureCategories += DiffFailureCategory.BLUEPRINT_INVALID
            pauseReasons += "Blueprint validation failed: ${blueprintValidation.issues.joinToString("; ") { "${it.code}:${it.message}" }}"
        }

        val bindingValidation = BlueprintValidator.validateBinding(blueprint, binding, current)
        if (!bindingValidation.valid) {
            for (issue in bindingValidation.issues) {
                when (issue.code) {
                    BlueprintValidationErrorCode.UNBOUND_ISLAND ->
                        failureCategories += DiffFailureCategory.UNBOUND_ISLAND
                    BlueprintValidationErrorCode.TEMPLATE_MISMATCH ->
                        failureCategories += DiffFailureCategory.TEMPLATE_MISMATCH
                    else ->
                        failureCategories += DiffFailureCategory.ISLAND_OR_ACCOUNT_MISMATCH
                }
                pauseReasons += issue.message
            }
        }

        if (baseline.accountKey != current.accountKey || baseline.islandInstanceId != current.islandInstanceId) {
            failureCategories += DiffFailureCategory.ISLAND_OR_ACCOUNT_MISMATCH
            pauseReasons += "Baseline and current snapshot ownership mismatch: S0=(${baseline.accountKey}/${baseline.islandInstanceId}), S1=(${current.accountKey}/${current.islandInstanceId})"
        }
        if (baseline.templateMapKey != current.templateMapKey) {
            failureCategories += DiffFailureCategory.TEMPLATE_MISMATCH
            pauseReasons += "Baseline and current snapshot template mismatch: S0=${baseline.templateMapKey}, S1=${current.templateMapKey}"
        }
        if (baseline.coordinateVersion != BlueprintContractConstants.COORDINATE_VERSION_V1 ||
            current.coordinateVersion != BlueprintContractConstants.COORDINATE_VERSION_V1 ||
            blueprint.coordinateVersion != BlueprintContractConstants.COORDINATE_VERSION_V1
        ) {
            failureCategories += DiffFailureCategory.COORDINATE_VERSION_MISMATCH
            pauseReasons += "Coordinate version mismatch; all inputs must use ${BlueprintContractConstants.COORDINATE_VERSION_V1}"
        }
        BlueprintDiffGates.validateSnapshotGridSpecs(baseline, current, pauseReasons, failureCategories)
        if (!baseline.manifestConsistent || !current.manifestConsistent) {
            failureCategories += DiffFailureCategory.SNAPSHOT_INCONSISTENT_ASYNC_READ
            val detail = listOfNotNull(baseline.consistencyFailureReason, current.consistencyFailureReason)
                .filter { it.isNotBlank() }
                .joinToString("; ")
            pauseReasons += "Snapshot async-read or manifest inconsistency detected${if (detail.isNotBlank()) ": $detail" else ""}"
        }
        if (current.capturedAtMs < baseline.capturedAtMs) {
            failureCategories += DiffFailureCategory.SNAPSHOT_STALE_OR_REVERSED
            pauseReasons += "Current snapshot timestamp (${current.capturedAtMs}) predates baseline (${baseline.capturedAtMs})"
        }
        if (expectedNavVersionId != null && current.navVersionId != expectedNavVersionId) {
            failureCategories += DiffFailureCategory.NAV_VERSION_MISMATCH
            pauseReasons += "Current navVersionId=${current.navVersionId} does not match expected $expectedNavVersionId"
        } else if (!allowNavVersionChange &&
            baseline.navVersionId.isNotEmpty() &&
            current.navVersionId.isNotEmpty() &&
            baseline.navVersionId != current.navVersionId
        ) {
            failureCategories += DiffFailureCategory.NAV_VERSION_MISMATCH
            pauseReasons += "Nav version switch or stale NAV mix detected: S0=${baseline.navVersionId}, S1=${current.navVersionId}"
        }

        // 前置硬失败时拒绝安全归因，所有目标保守标为 UNKNOWN 且严禁发任何执行指令
        if (pauseReasons.isNotEmpty()) {
            return buildHardGateBlockedReport(
                blueprint = blueprint,
                baseline = baseline,
                current = current,
                pauseReasons = pauseReasons,
                failureCategories = failureCategories,
            )
        }

        // 2. 检查保护区与作用区外意外变化（CONFLICT）
        val conflicts = mutableListOf<UnexpectedChangeConflict>()
        detectUnexpectedTerrainChanges(blueprint, baseline, current, conflicts, failureCategories)
        detectUnexpectedObjectChanges(blueprint, baseline, current, conflicts, failureCategories)

        // 3. 地形目标按唯一世界格去重差分
        val terrainTargets = blueprint.targets.filter { it.kind == BlueprintContractConstants.TARGET_KIND_TERRAIN }
        val terrainLayerEvidence = current.layers[BlueprintLayerKind.TERRAIN_HEIGHT]
        if (terrainTargets.isNotEmpty() && terrainLayerEvidence != null) {
            when (terrainLayerEvidence.availability) {
                LayerAvailability.MISSING, LayerAvailability.UNREADABLE ->
                    failureCategories += DiffFailureCategory.MISSING_REQUIRED_LAYER
                LayerAvailability.INTERPOLATED, LayerAvailability.UNVERIFIED ->
                    failureCategories += DiffFailureCategory.INTERPOLATED_OR_UNVERIFIED_DATA
                LayerAvailability.PRESENT, LayerAvailability.KNOWN_EMPTY -> Unit
            }
        }

        val terrainCellDiffs = evaluateTerrainCells(
            blueprint = blueprint,
            terrainTargets = terrainTargets,
            baseline = baseline,
            current = current,
            terrainLayerEvidence = terrainLayerEvidence,
            journal = journal,
            strictUnknownBaseline = strictUnknownBaseline,
            conflicts = conflicts,
            failureCategories = failureCategories,
        )

        // 4. 物件目标按实例差分（KT-01：缺失 OBJECTS 层按 MISSING 处理，与 KNOWN_EMPTY 严格区分）
        val objectTargets = blueprint.targets.filter { it.kind == BlueprintContractConstants.TARGET_KIND_OBJECT }
        val objectLayerEvidence = current.layers[BlueprintLayerKind.OBJECTS]
        BlueprintDiffGates.recordObjectsLayerFailureIfNeeded(
            hasObjectTargets = objectTargets.isNotEmpty(),
            objectLayerEvidence = objectLayerEvidence,
            failureCategories = failureCategories,
        )

        val objectTargetDiffs = evaluateObjectTargets(
            blueprint = blueprint,
            objectTargets = objectTargets,
            baseline = baseline,
            current = current,
            objectLayerEvidence = objectLayerEvidence,
            journal = journal,
            strictUnknownBaseline = strictUnknownBaseline,
            conflicts = conflicts,
            failureCategories = failureCategories,
        )

        // 5. 若存在任何 CONFLICT，优先暂停整批执行并记录清晰暂停原因，但绝不抹去已核实项
        if (conflicts.isNotEmpty()) {
            val protectedCount = conflicts.count { it.kind == ConflictKind.PROTECTED_ZONE_MODIFIED }
            val outOfScopeCount = conflicts.count { it.kind == ConflictKind.OUT_OF_SCOPE_MODIFIED }
            val regressedCount = conflicts.count { it.kind == ConflictKind.BASELINE_SATISFIED_BROKEN }
            val summaryParts = buildList {
                if (protectedCount > 0) add("protected_zone_modified=$protectedCount")
                if (outOfScopeCount > 0) add("out_of_scope_modified=$outOfScopeCount")
                if (regressedCount > 0) add("baseline_satisfied_broken=$regressedCount")
            }
            pauseReasons += "Execution paused due to ${conflicts.size} conflict(s) (${summaryParts.joinToString(", ")}); verified items preserved, manual review and replanning required"
        }

        val unconfirmedJournal = journal?.findUnconfirmedEntry(
            islandInstanceId = current.islandInstanceId,
            blueprintId = blueprint.blueprintId,
            revision = blueprint.revision,
        )
        if (unconfirmedJournal != null) {
            pauseReasons += "Local execution journal has unconfirmed entry ${unconfirmedJournal.key.canonicalKey()} (${unconfirmedJournal.submissionStatus}); refresh snapshot to reconcile first"
        }

        val executionPaused = pauseReasons.isNotEmpty()
        val terrainProgress = ProgressCounters.fromStates(terrainCellDiffs.map { it.state })
        val objectProgress = ProgressCounters.fromStates(objectTargetDiffs.map { it.state })

        // 6. 仅在不暂停时计算依赖就绪且确认为 PENDING 的可执行清单（UNKNOWN 绝不触发补做）
        val actionableTargetIds = mutableListOf<String>()
        val actionableCells = mutableListOf<WorldCell>()
        if (!executionPaused) {
            val satisfiedTargetIds = computeSatisfiedTargetIds(blueprint, terrainCellDiffs, objectTargetDiffs)
            val diffsByTargetId = HashMap<String, MutableList<TerrainCellDiffItem>>()
            for (cellDiff in terrainCellDiffs) {
                for (tid in cellDiff.targetIds) {
                    diffsByTargetId.getOrPut(tid) { mutableListOf() } += cellDiff
                }
            }
            val objectDiffById = objectTargetDiffs.associateBy { it.targetId }

            for (target in blueprint.targets) {
                val depsSatisfied = target.dependsOn.all { it in satisfiedTargetIds }
                if (!depsSatisfied) continue
                if (target.kind == BlueprintContractConstants.TARGET_KIND_TERRAIN) {
                    val cellItems = diffsByTargetId[target.id].orEmpty()
                    val pendingCells = cellItems.filter { it.state == TargetProgressState.PENDING }.map { it.cell }
                    if (pendingCells.isNotEmpty()) {
                        actionableTargetIds += target.id
                        for (cell in pendingCells) {
                            if (cell !in actionableCells) actionableCells += cell
                        }
                    }
                } else if (target.kind == BlueprintContractConstants.TARGET_KIND_OBJECT) {
                    val item = objectDiffById[target.id]
                    if (item?.state == TargetProgressState.PENDING) {
                        actionableTargetIds += target.id
                    }
                }
            }
        }

        return ObservationDiffReport(
            blueprintId = blueprint.blueprintId,
            revision = blueprint.revision,
            baselineSnapshotId = baseline.snapshotId,
            currentSnapshotId = current.snapshotId,
            executionPaused = executionPaused,
            pauseReasons = pauseReasons,
            failureCategories = failureCategories,
            terrainProgress = terrainProgress,
            objectProgress = objectProgress,
            terrainCellDiffs = terrainCellDiffs,
            objectTargetDiffs = objectTargetDiffs,
            conflicts = conflicts,
            actionablePendingTargetIds = actionableTargetIds,
            actionablePendingCells = actionableCells,
        )
    }

    private fun buildHardGateBlockedReport(
        blueprint: BlueprintDocument,
        baseline: BlueprintWorldSnapshot,
        current: BlueprintWorldSnapshot,
        pauseReasons: List<String>,
        failureCategories: Set<DiffFailureCategory>,
    ): ObservationDiffReport {
        val reason = pauseReasons.first()
        val uniqueTerrainCells = LinkedHashMap<WorldCell, MutableList<String>>()
        val objectDiffs = mutableListOf<ObjectTargetDiffItem>()
        for (target in blueprint.targets) {
            if (target.kind == BlueprintContractConstants.TARGET_KIND_TERRAIN) {
                for (cell in target.footprintCells()) {
                    uniqueTerrainCells.getOrPut(cell) { mutableListOf() } += target.id
                }
            } else if (target.kind == BlueprintContractConstants.TARGET_KIND_OBJECT) {
                objectDiffs += ObjectTargetDiffItem(
                    targetId = target.id,
                    expectedAnchor = WorldCell(target.gx, target.gz),
                    expectedFootprint = target.footprintCells(),
                    state = TargetProgressState.UNKNOWN,
                    reason = reason,
                )
            }
        }
        val terrainDiffs = uniqueTerrainCells.map { (cell, tids) ->
            TerrainCellDiffItem(
                cell = cell,
                targetIds = tids,
                state = TargetProgressState.UNKNOWN,
                baselineAvailability = baseline.terrainCells[cell]?.availability ?: LayerAvailability.UNVERIFIED,
                currentAvailability = current.terrainCells[cell]?.availability ?: LayerAvailability.UNVERIFIED,
                reason = reason,
            )
        }
        return ObservationDiffReport(
            blueprintId = blueprint.blueprintId,
            revision = blueprint.revision,
            baselineSnapshotId = baseline.snapshotId,
            currentSnapshotId = current.snapshotId,
            executionPaused = true,
            pauseReasons = pauseReasons,
            failureCategories = failureCategories,
            terrainProgress = ProgressCounters.fromStates(terrainDiffs.map { it.state }),
            objectProgress = ProgressCounters.fromStates(objectDiffs.map { it.state }),
            terrainCellDiffs = terrainDiffs,
            objectTargetDiffs = objectDiffs,
            conflicts = emptyList(),
            actionablePendingTargetIds = emptyList(),
            actionablePendingCells = emptyList(),
        )
    }

    private fun detectUnexpectedTerrainChanges(
        blueprint: BlueprintDocument,
        baseline: BlueprintWorldSnapshot,
        current: BlueprintWorldSnapshot,
        conflicts: MutableList<UnexpectedChangeConflict>,
        failureCategories: MutableSet<DiffFailureCategory>,
    ) {
        val allCells = (baseline.terrainCells.keys + current.terrainCells.keys)
            .sortedWith(compareBy<WorldCell> { it.gz }.thenBy { it.gx })

        for (cell in allCells) {
            val inProtected = blueprint.isInProtectedZone(cell)
            val outsideScope = !blueprint.isInScope(cell)
            if (!inProtected && !outsideScope) continue

            val obs0 = baseline.terrainCells[cell] ?: continue
            val obs1 = current.terrainCells[cell] ?: continue
            if (obs0.availability != LayerAvailability.PRESENT || obs1.availability != LayerAvailability.PRESENT) {
                continue
            }
            if (hasTerrainObservationChanged(obs0, obs1)) {
                val kind = if (inProtected) {
                    failureCategories += DiffFailureCategory.PROTECTED_ZONE_CHANGED
                    ConflictKind.PROTECTED_ZONE_MODIFIED
                } else {
                    failureCategories += DiffFailureCategory.OUT_OF_SCOPE_UNEXPECTED_CHANGE
                    ConflictKind.OUT_OF_SCOPE_MODIFIED
                }
                conflicts += UnexpectedChangeConflict(
                    kind = kind,
                    cell = cell,
                    beforeSummary = formatTerrainSummary(obs0),
                    afterSummary = formatTerrainSummary(obs1),
                    reason = if (inProtected) {
                        "Unexpected change inside protected zone at (${cell.gx}, ${cell.gz})"
                    } else {
                        "Unexpected change outside blueprint scope at (${cell.gx}, ${cell.gz})"
                    },
                )
            }
        }
    }

    private fun detectUnexpectedObjectChanges(
        blueprint: BlueprintDocument,
        baseline: BlueprintWorldSnapshot,
        current: BlueprintWorldSnapshot,
        conflicts: MutableList<UnexpectedChangeConflict>,
        failureCategories: MutableSet<DiffFailureCategory>,
    ) {
        val baseAvail = BlueprintDiffGates.effectiveObjectsAvailability(baseline.layers[BlueprintLayerKind.OBJECTS])
        val currAvail = BlueprintDiffGates.effectiveObjectsAvailability(current.layers[BlueprintLayerKind.OBJECTS])
        if (!BlueprintDiffGates.isObjectsLayerObservable(baseAvail) ||
            !BlueprintDiffGates.isObjectsLayerObservable(currAvail)
        ) {
            return
        }
        val baseById = if (baseAvail == LayerAvailability.KNOWN_EMPTY) {
            emptyMap()
        } else {
            baseline.objects.filter { it.availability == LayerAvailability.PRESENT }.associateBy { it.instanceId }
        }
        val currById = if (currAvail == LayerAvailability.KNOWN_EMPTY) {
            emptyMap()
        } else {
            current.objects.filter { it.availability == LayerAvailability.PRESENT }.associateBy { it.instanceId }
        }
        val allIds = (baseById.keys + currById.keys).sorted()
        for (id in allIds) {
            val b = baseById[id]
            val c = currById[id]
            val changed = when {
                b == null || c == null -> true
                b.anchor != c.anchor || b.footprint != c.footprint || b.catalogId != c.catalogId || b.rotationDeg != c.rotationDeg -> true
                else -> false
            }
            if (!changed) continue

            val affectedCells = (b?.footprint.orEmpty() + c?.footprint.orEmpty())
            val touchedProtected = affectedCells.firstOrNull { blueprint.isInProtectedZone(it) }
            val touchedOutside = affectedCells.firstOrNull { !blueprint.isInScope(it) }
            if (touchedProtected != null) {
                failureCategories += DiffFailureCategory.PROTECTED_ZONE_CHANGED
                conflicts += UnexpectedChangeConflict(
                    kind = ConflictKind.PROTECTED_ZONE_MODIFIED,
                    cell = touchedProtected,
                    beforeSummary = b?.let { "${it.instanceId}@${it.anchor}" } ?: "absent",
                    afterSummary = c?.let { "${it.instanceId}@${it.anchor}" } ?: "absent",
                    reason = "Unexpected object change inside protected zone: $id",
                )
            } else if (touchedOutside != null) {
                failureCategories += DiffFailureCategory.OUT_OF_SCOPE_UNEXPECTED_CHANGE
                conflicts += UnexpectedChangeConflict(
                    kind = ConflictKind.OUT_OF_SCOPE_MODIFIED,
                    cell = touchedOutside,
                    beforeSummary = b?.let { "${it.instanceId}@${it.anchor}" } ?: "absent",
                    afterSummary = c?.let { "${it.instanceId}@${it.anchor}" } ?: "absent",
                    reason = "Unexpected object change outside blueprint scope: $id",
                )
            }
        }
    }

    private fun evaluateTerrainCells(
        blueprint: BlueprintDocument,
        terrainTargets: List<BlueprintTarget>,
        baseline: BlueprintWorldSnapshot,
        current: BlueprintWorldSnapshot,
        terrainLayerEvidence: LayerEvidence?,
        journal: ExecutionJournal?,
        strictUnknownBaseline: Boolean = false,
        conflicts: MutableList<UnexpectedChangeConflict>,
        failureCategories: MutableSet<DiffFailureCategory>,
    ): List<TerrainCellDiffItem> {
        val mergedByCell = LinkedHashMap<WorldCell, Pair<MutableList<String>, BlueprintTargetSet>>()
        for (target in terrainTargets) {
            for (cell in target.footprintCells()) {
                val existing = mergedByCell[cell]
                if (existing == null) {
                    mergedByCell[cell] = mutableListOf(target.id) to target.set
                } else {
                    existing.first += target.id
                    mergedByCell[cell] = existing.first to mergeTargetSets(existing.second, target.set)
                }
            }
        }

        val layerUnavailable = terrainLayerEvidence != null && terrainLayerEvidence.availability != LayerAvailability.PRESENT
        val unavailableAvailability = terrainLayerEvidence?.availability
        val unavailableDigest = terrainLayerEvidence?.sourceDigest.orEmpty()
        val results = ArrayList<TerrainCellDiffItem>(mergedByCell.size)

        for ((cell, pair) in mergedByCell) {
            val (targetIds, targetSet) = pair
            val obs0 = baseline.terrainCells[cell]
            val obs1 = current.terrainCells[cell]
            val baseAvail = obs0?.availability ?: LayerAvailability.MISSING
            val currAvail = when {
                layerUnavailable && unavailableAvailability != null -> unavailableAvailability
                obs1 != null -> obs1.availability
                else -> LayerAvailability.MISSING
            }

            if (layerUnavailable) {
                results += TerrainCellDiffItem(
                    cell = cell,
                    targetIds = targetIds,
                    state = TargetProgressState.UNKNOWN,
                    baselineAvailability = baseAvail,
                    currentAvailability = currAvail,
                    expectedBuildLevel = targetSet.buildLevel,
                    baselineBuildLevel = obs0?.buildLevel,
                    currentBuildLevel = obs1?.buildLevel,
                    reason = "Terrain height layer is $currAvail; cannot verify target cell",
                    evidenceId = unavailableDigest,
                )
                continue
            }

            val m1 = matchTerrainObservation(obs1, targetSet)
            val m0 = matchTerrainObservation(obs0, targetSet)
            val latestJournal = targetIds.firstNotNullOfOrNull { tid ->
                journal?.latestEntryForTarget(current.islandInstanceId, blueprint.blueprintId, blueprint.revision, tid)
            }

            if (m1.outcome == MatchOutcome.INDETERMINATE) {
                if (currAvail == LayerAvailability.INTERPOLATED || currAvail == LayerAvailability.UNVERIFIED) {
                    failureCategories += DiffFailureCategory.INTERPOLATED_OR_UNVERIFIED_DATA
                } else {
                    failureCategories += DiffFailureCategory.MISSING_REQUIRED_LAYER
                }
                results += TerrainCellDiffItem(
                    cell = cell,
                    targetIds = targetIds,
                    state = TargetProgressState.UNKNOWN,
                    baselineAvailability = baseAvail,
                    currentAvailability = currAvail,
                    expectedBuildLevel = targetSet.buildLevel,
                    baselineBuildLevel = obs0?.buildLevel,
                    currentBuildLevel = obs1?.buildLevel,
                    reason = m1.reason,
                    evidenceId = obs1?.sourceEvidenceId.orEmpty(),
                )
                continue
            }

            if (m1.outcome == MatchOutcome.SATISFIED) {
                val hasJournalEvidence =
                    latestJournal?.submissionStatus == JournalSubmissionStatus.SUBMITTED_WAITING_SYNC ||
                        latestJournal?.submissionStatus == JournalSubmissionStatus.CONFIRMED_VERIFIED
                val state = when {
                    m0.outcome == MatchOutcome.SATISFIED -> TargetProgressState.ALREADY_PRESENT
                    m0.outcome == MatchOutcome.NOT_SATISFIED -> TargetProgressState.VERIFIED
                    hasJournalEvidence -> TargetProgressState.VERIFIED
                    // KT-05：严格基线模式下，基线为 UNKNOWN 且无执行流水佐证时不得草率归因为 ALREADY_PRESENT
                    strictUnknownBaseline -> {
                        failureCategories += DiffFailureCategory.AMBIGUOUS_ATTRIBUTION
                        TargetProgressState.UNKNOWN
                    }
                    else -> TargetProgressState.ALREADY_PRESENT
                }
                val reason = when (state) {
                    TargetProgressState.ALREADY_PRESENT ->
                        "Baseline already satisfied declared properties (not counted as current-round work)"
                    TargetProgressState.UNKNOWN ->
                        "Baseline observation is indeterminate without journal evidence; attribution remains UNKNOWN"
                    else ->
                        "Observed before/after change matches target properties (verified)"
                }
                results += TerrainCellDiffItem(
                    cell = cell,
                    targetIds = targetIds,
                    state = state,
                    baselineAvailability = baseAvail,
                    currentAvailability = currAvail,
                    expectedBuildLevel = targetSet.buildLevel,
                    baselineBuildLevel = obs0?.buildLevel,
                    currentBuildLevel = obs1?.buildLevel,
                    reason = reason,
                    evidenceId = obs1?.sourceEvidenceId.orEmpty(),
                )
                continue
            }

            // m1 == NOT_SATISFIED：优先检查基线已满足被破坏 -> CONFLICT
            if (m0.outcome == MatchOutcome.SATISFIED) {
                failureCategories += DiffFailureCategory.BASELINE_SATISFIED_REGRESSED
                conflicts += UnexpectedChangeConflict(
                    kind = ConflictKind.BASELINE_SATISFIED_BROKEN,
                    cell = cell,
                    targetId = targetIds.firstOrNull(),
                    beforeSummary = obs0?.let { formatTerrainSummary(it) } ?: "satisfied",
                    afterSummary = obs1?.let { formatTerrainSummary(it) } ?: "unsatisfied",
                    reason = "Baseline-satisfied target cell (${cell.gx}, ${cell.gz}) regressed in current snapshot",
                )
                results += TerrainCellDiffItem(
                    cell = cell,
                    targetIds = targetIds,
                    state = TargetProgressState.CONFLICT,
                    baselineAvailability = baseAvail,
                    currentAvailability = currAvail,
                    expectedBuildLevel = targetSet.buildLevel,
                    baselineBuildLevel = obs0?.buildLevel,
                    currentBuildLevel = obs1?.buildLevel,
                    reason = "Baseline-satisfied cell regressed; marked CONFLICT",
                    evidenceId = obs1?.sourceEvidenceId.orEmpty(),
                )
                continue
            }

            val blockedReason = obs1?.blockedReason
            val stateAndReason = when {
                obs1 != null && (!obs1.operable || !blockedReason.isNullOrBlank()) ->
                    TargetProgressState.BLOCKED to (blockedReason ?: "Target cell is inoperable or blocked")

                latestJournal?.submissionStatus == JournalSubmissionStatus.CONFIRMED_BLOCKED ->
                    TargetProgressState.BLOCKED to (latestJournal.note.ifBlank { "Execution journal recorded explicit block" })

                latestJournal?.submissionStatus == JournalSubmissionStatus.SUBMITTED_WAITING_SYNC ||
                    latestJournal?.observationResult == TargetProgressState.WAITING_SYNC ->
                    TargetProgressState.WAITING_SYNC to "Operation submitted; awaiting save sync (retry forbidden)"

                latestJournal?.submissionStatus == JournalSubmissionStatus.UNCONFIRMED_UNKNOWN ->
                    TargetProgressState.UNKNOWN to "Previous operation outcome is unconfirmed; refresh snapshot to reconcile"

                else ->
                    TargetProgressState.PENDING to m1.reason
            }

            results += TerrainCellDiffItem(
                cell = cell,
                targetIds = targetIds,
                state = stateAndReason.first,
                baselineAvailability = baseAvail,
                currentAvailability = currAvail,
                expectedBuildLevel = targetSet.buildLevel,
                baselineBuildLevel = obs0?.buildLevel,
                currentBuildLevel = obs1?.buildLevel,
                reason = stateAndReason.second,
                evidenceId = obs1?.sourceEvidenceId.orEmpty(),
            )
        }
        return results
    }

    private fun evaluateObjectTargets(
        blueprint: BlueprintDocument,
        objectTargets: List<BlueprintTarget>,
        baseline: BlueprintWorldSnapshot,
        current: BlueprintWorldSnapshot,
        objectLayerEvidence: LayerEvidence?,
        journal: ExecutionJournal?,
        strictUnknownBaseline: Boolean = false,
        conflicts: MutableList<UnexpectedChangeConflict>,
        failureCategories: MutableSet<DiffFailureCategory>,
    ): List<ObjectTargetDiffItem> {
        val effectiveObjAvailability = BlueprintDiffGates.effectiveObjectsAvailability(objectLayerEvidence)
        val layerUnavailable = !BlueprintDiffGates.isObjectsLayerObservable(effectiveObjAvailability)
        val baselineObjObservable = BlueprintDiffGates.isObjectsLayerObservable(
            BlueprintDiffGates.effectiveObjectsAvailability(baseline.layers[BlueprintLayerKind.OBJECTS]),
        )
        val baselinePresent = baseline.objects.filter { it.availability == LayerAvailability.PRESENT }
        val currentPresent = if (effectiveObjAvailability == LayerAvailability.KNOWN_EMPTY) {
            emptyList()
        } else {
            current.objects.filter { it.availability == LayerAvailability.PRESENT }
        }
        val baselineIds = baselinePresent.map { it.instanceId }.toSet()

        // 两阶段归因：先收集所有已被任一目标精确占地认领的实例，避免它们污染其他目标的偏位候选池
        val exactFootprintSets = objectTargets.map { it.footprintCells().toSet() }
        val claimedInstanceIds = currentPresent
            .filter { obj -> exactFootprintSets.any { it == obj.footprint } }
            .map { it.instanceId }
            .toSet()

        return objectTargets.map { target ->
            val expectedAnchor = WorldCell(target.gx, target.gz)
            // KT-06：显式声明支点偏移时使用真实支点作为锚点参照，避免仅以包围盒左上角误判错位
            val expectedPivot = WorldCell(
                gx = target.gx + (target.pivotOffsetGx ?: 0),
                gz = target.gz + (target.pivotOffsetGz ?: 0),
            )
            val expectedFootprintList = target.footprintCells()
            val expectedFootprintSet = expectedFootprintList.toSet()

            if (layerUnavailable) {
                return@map ObjectTargetDiffItem(
                    targetId = target.id,
                    expectedAnchor = expectedAnchor,
                    expectedFootprint = expectedFootprintList,
                    state = TargetProgressState.UNKNOWN,
                    reason = "Objects layer is $effectiveObjAvailability; cannot verify object instance",
                )
            }

            val latestJournal = journal?.latestEntryForTarget(
                current.islandInstanceId,
                blueprint.blueprintId,
                blueprint.revision,
                target.id,
            )

            val currAtFootprint = currentPresent.filter { it.footprint == expectedFootprintSet }
            val baseAtFootprint = baselinePresent.filter { it.footprint == expectedFootprintSet }

            if (currAtFootprint.size > 1) {
                failureCategories += DiffFailureCategory.AMBIGUOUS_ATTRIBUTION
                return@map ObjectTargetDiffItem(
                    targetId = target.id,
                    expectedAnchor = expectedAnchor,
                    expectedFootprint = expectedFootprintList,
                    state = TargetProgressState.UNKNOWN,
                    reason = "Multiple (${currAtFootprint.size}) candidate object instances share target footprint; attribution ambiguous",
                )
            }

            val matchedCurr = currAtFootprint.singleOrNull()
            val matchedBase = baseAtFootprint.singleOrNull()

            if (matchedCurr != null) {
                if (!matchedCurr.operable || !matchedCurr.blockedReason.isNullOrBlank()) {
                    return@map ObjectTargetDiffItem(
                        targetId = target.id,
                        expectedAnchor = expectedAnchor,
                        expectedFootprint = expectedFootprintList,
                        state = TargetProgressState.BLOCKED,
                        matchedInstanceId = matchedCurr.instanceId,
                        reason = matchedCurr.blockedReason ?: "Object target is blocked",
                    )
                }
                val attrMatch = matchObjectAttributes(matchedCurr, target.set)
                return@map when (attrMatch.outcome) {
                    MatchOutcome.INDETERMINATE -> ObjectTargetDiffItem(
                        targetId = target.id,
                        expectedAnchor = expectedAnchor,
                        expectedFootprint = expectedFootprintList,
                        state = TargetProgressState.UNKNOWN,
                        footprintConfirmed = true,
                        modelPendingVerification = true,
                        matchedInstanceId = matchedCurr.instanceId,
                        reason = "Footprint confirmed; model pending verification: ${attrMatch.reason}",
                    )

                    MatchOutcome.NOT_SATISFIED -> {
                        val wasBaselineSatisfied = matchedBase != null &&
                            matchObjectAttributes(matchedBase, target.set).outcome == MatchOutcome.SATISFIED
                        if (wasBaselineSatisfied) {
                            BlueprintDiffGates.buildInPlaceRegressionConflictItem(
                                target = target,
                                expectedAnchor = expectedAnchor,
                                expectedFootprintList = expectedFootprintList,
                                matchedBase = matchedBase,
                                matchedCurr = matchedCurr,
                                mismatchReason = attrMatch.reason,
                                conflicts = conflicts,
                                failureCategories = failureCategories,
                            )
                        } else {
                            ObjectTargetDiffItem(
                                targetId = target.id,
                                expectedAnchor = expectedAnchor,
                                expectedFootprint = expectedFootprintList,
                                state = TargetProgressState.MISPLACED,
                                footprintConfirmed = true,
                                matchedInstanceId = matchedCurr.instanceId,
                                misplacedDeltaGx = 0,
                                misplacedDeltaGz = 0,
                                reason = "Footprint matched but rotation or attributes differ: ${attrMatch.reason}",
                            )
                        }
                    }

                    MatchOutcome.SATISFIED -> {
                        val wasAlreadyPresent = matchedBase != null &&
                            matchObjectAttributes(matchedBase, target.set).outcome == MatchOutcome.SATISFIED
                        val hasJournalEvidence =
                            latestJournal?.submissionStatus == JournalSubmissionStatus.SUBMITTED_WAITING_SYNC ||
                                latestJournal?.submissionStatus == JournalSubmissionStatus.CONFIRMED_VERIFIED
                        val state = when {
                            wasAlreadyPresent -> TargetProgressState.ALREADY_PRESENT
                            // KT-05：严格基线模式下，若基线物件层不可观测且无执行流水佐证，拒绝草率归因为 VERIFIED
                            strictUnknownBaseline && !baselineObjObservable && !hasJournalEvidence -> {
                                failureCategories += DiffFailureCategory.AMBIGUOUS_ATTRIBUTION
                                TargetProgressState.UNKNOWN
                            }
                            else -> TargetProgressState.VERIFIED
                        }
                        ObjectTargetDiffItem(
                            targetId = target.id,
                            expectedAnchor = expectedAnchor,
                            expectedFootprint = expectedFootprintList,
                            state = state,
                            footprintConfirmed = true,
                            matchedInstanceId = matchedCurr.instanceId,
                            reason = when (state) {
                                TargetProgressState.ALREADY_PRESENT ->
                                    "Baseline already contains satisfied object instance"
                                TargetProgressState.UNKNOWN ->
                                    "Baseline objects layer is unobservable without journal evidence; attribution remains UNKNOWN"
                                else ->
                                    "Object footprint and all declared properties verified"
                            },
                        )
                    }
                }
            }

            // 当前占地无匹配，先判断基线是否原本已满足 -> 破坏冲突
            if (matchedBase != null && matchObjectAttributes(matchedBase, target.set).outcome == MatchOutcome.SATISFIED) {
                failureCategories += DiffFailureCategory.BASELINE_SATISFIED_REGRESSED
                conflicts += UnexpectedChangeConflict(
                    kind = ConflictKind.BASELINE_SATISFIED_BROKEN,
                    cell = expectedAnchor,
                    targetId = target.id,
                    beforeSummary = "${matchedBase.instanceId}@${matchedBase.anchor}",
                    afterSummary = "absent",
                    reason = "Baseline-satisfied object target ${target.id} disappeared in current snapshot",
                )
                return@map ObjectTargetDiffItem(
                    targetId = target.id,
                    expectedAnchor = expectedAnchor,
                    expectedFootprint = expectedFootprintList,
                    state = TargetProgressState.CONFLICT,
                    reason = "Baseline-satisfied object target regressed",
                )
            }

            // 检查在作用域内是否唯一新增了未被其他目标认领、且形状、支点/锚点与型号相符但位置偏移的物件 -> MISPLACED；多候选拒绝一对多归因
            val declaredPivotAttr = target.set.extraAttributes?.get("pivot")
            val declaredAnchorAttr = target.set.extraAttributes?.get("anchor")
            val newlyAddedShapeMatches = currentPresent.filter { obj ->
                val catalogMatches = when {
                    target.set.catalogId == null -> true
                    obj.catalogId == null -> false
                    else -> obj.catalogId == target.set.catalogId
                }
                // KT-06：若目标在 target.set 显式声明了 pivot/anchor 属性，候选物件必须与之对齐
                val pivotAttrMatches = declaredPivotAttr == null || obj.attributes?.get("pivot") == declaredPivotAttr
                val anchorAttrMatches = declaredAnchorAttr == null || obj.attributes?.get("anchor") == declaredAnchorAttr
                obj.instanceId !in baselineIds &&
                    obj.instanceId !in claimedInstanceIds &&
                    obj.footprint.size == expectedFootprintSet.size &&
                    obj.footprint.all { blueprint.isInScope(it) } &&
                    hasSameRelativeShape(obj.footprint, obj.anchor, expectedFootprintSet, expectedPivot) &&
                    catalogMatches &&
                    pivotAttrMatches &&
                    anchorAttrMatches
            }
            if (newlyAddedShapeMatches.size > 1) {
                failureCategories += DiffFailureCategory.AMBIGUOUS_ATTRIBUTION
                return@map ObjectTargetDiffItem(
                    targetId = target.id,
                    expectedAnchor = expectedAnchor,
                    expectedFootprint = expectedFootprintList,
                    state = TargetProgressState.UNKNOWN,
                    reason = "Multiple (${newlyAddedShapeMatches.size}) tied misplaced candidates found; one-to-many attribution rejected",
                )
            }
            if (newlyAddedShapeMatches.size == 1) {
                val misplacedObj = newlyAddedShapeMatches.single()
                val dx = misplacedObj.anchor.gx - expectedPivot.gx
                val dz = misplacedObj.anchor.gz - expectedPivot.gz
                return@map ObjectTargetDiffItem(
                    targetId = target.id,
                    expectedAnchor = expectedAnchor,
                    expectedFootprint = expectedFootprintList,
                    state = TargetProgressState.MISPLACED,
                    matchedInstanceId = misplacedObj.instanceId,
                    misplacedDeltaGx = dx,
                    misplacedDeltaGz = dz,
                    reason = "Newly added object uniquely matched at offset (dGx=$dx, dGz=$dz); manual review required, no auto-move",
                )
            }

            when {
                latestJournal?.submissionStatus == JournalSubmissionStatus.CONFIRMED_BLOCKED ->
                    ObjectTargetDiffItem(
                        targetId = target.id,
                        expectedAnchor = expectedAnchor,
                        expectedFootprint = expectedFootprintList,
                        state = TargetProgressState.BLOCKED,
                        reason = latestJournal.note.ifBlank { "Execution journal recorded explicit block" },
                    )

                latestJournal?.submissionStatus == JournalSubmissionStatus.SUBMITTED_WAITING_SYNC ||
                    latestJournal?.observationResult == TargetProgressState.WAITING_SYNC ->
                    ObjectTargetDiffItem(
                        targetId = target.id,
                        expectedAnchor = expectedAnchor,
                        expectedFootprint = expectedFootprintList,
                        state = TargetProgressState.WAITING_SYNC,
                        reason = "Object placement submitted; awaiting save snapshot sync (retry forbidden)",
                    )

                latestJournal?.submissionStatus == JournalSubmissionStatus.UNCONFIRMED_UNKNOWN ->
                    ObjectTargetDiffItem(
                        targetId = target.id,
                        expectedAnchor = expectedAnchor,
                        expectedFootprint = expectedFootprintList,
                        state = TargetProgressState.UNKNOWN,
                        reason = "Object submission outcome unconfirmed; refresh snapshot to reconcile",
                    )

                else ->
                    ObjectTargetDiffItem(
                        targetId = target.id,
                        expectedAnchor = expectedAnchor,
                        expectedFootprint = expectedFootprintList,
                        state = TargetProgressState.PENDING,
                        reason = "No matching object at target footprint; pending placement",
                    )
            }
        }
    }

    private fun matchTerrainObservation(
        obs: TerrainCellObservation?,
        targetSet: BlueprintTargetSet,
    ): MatchDetail {
        if (obs == null) {
            return MatchDetail(MatchOutcome.INDETERMINATE, "Missing cell observation (never treated as empty or satisfied)")
        }
        if (obs.availability != LayerAvailability.PRESENT) {
            return MatchDetail(
                MatchOutcome.INDETERMINATE,
                "Cell observation availability is ${obs.availability} (missing/interpolated/unverified data cannot verify completion)",
            )
        }
        // 只检查蓝图显式声明的非 null 字段；未声明字段严格按 defaultPolicy = KEEP 忽略
        targetSet.buildLevel?.let { expectedLevel ->
            val actualLevel = obs.buildLevel
                ?: return MatchDetail(MatchOutcome.INDETERMINATE, "Missing valid buildLevel observation")
            if (actualLevel != expectedLevel) {
                return MatchDetail(MatchOutcome.NOT_SATISFIED, "Observed buildLevel=$actualLevel, expected=$expectedLevel")
            }
        }
        targetSet.waterPresent?.let { expectedWater ->
            val actualWater = obs.waterPresent
                ?: return MatchDetail(MatchOutcome.INDETERMINATE, "Missing valid waterPresent observation")
            if (actualWater != expectedWater) {
                return MatchDetail(MatchOutcome.NOT_SATISFIED, "Observed waterPresent=$actualWater, expected=$expectedWater")
            }
        }
        targetSet.terrainTag?.let { expectedTag ->
            val actualTag = obs.terrainTag
                ?: return MatchDetail(MatchOutcome.INDETERMINATE, "Missing valid terrainTag observation")
            if (actualTag != expectedTag) {
                return MatchDetail(MatchOutcome.NOT_SATISFIED, "Observed terrainTag=$actualTag, expected=$expectedTag")
            }
        }
        return MatchDetail(MatchOutcome.SATISFIED, "All declared terrain properties satisfied")
    }

    private fun matchObjectAttributes(
        obj: ObservedObjectInstance,
        targetSet: BlueprintTargetSet,
    ): MatchDetail {
        targetSet.catalogId?.let { expectedCatalog ->
            val actualCatalog = obj.catalogId
                ?: return MatchDetail(MatchOutcome.INDETERMINATE, "Missing object catalogId evidence")
            if (actualCatalog != expectedCatalog) {
                return MatchDetail(MatchOutcome.NOT_SATISFIED, "Observed catalogId=$actualCatalog, expected=$expectedCatalog")
            }
        }
        targetSet.rotationDeg?.let { expectedRot ->
            val actualRot = obj.rotationDeg
                ?: return MatchDetail(MatchOutcome.INDETERMINATE, "Missing object rotationDeg evidence")
            val normActual = ((actualRot % 360) + 360) % 360
            val normExpected = ((expectedRot % 360) + 360) % 360
            if (normActual != normExpected) {
                return MatchDetail(MatchOutcome.NOT_SATISFIED, "Observed rotationDeg=$normActual, expected=$normExpected")
            }
        }
        targetSet.extraAttributes?.forEach { (k, expectedVal) ->
            val actualVal = obj.attributes[k]
                ?: return MatchDetail(MatchOutcome.INDETERMINATE, "Missing object attribute '$k' evidence")
            if (actualVal != expectedVal) {
                return MatchDetail(MatchOutcome.NOT_SATISFIED, "Observed attribute '$k'=$actualVal, expected=$expectedVal")
            }
        }
        return MatchDetail(MatchOutcome.SATISFIED, "All declared object properties satisfied")
    }

    private fun hasTerrainObservationChanged(
        before: TerrainCellObservation,
        after: TerrainCellObservation,
    ): Boolean {
        if (before.buildLevel != after.buildLevel) return true
        if (before.waterPresent != after.waterPresent) return true
        if (before.terrainTag != after.terrainTag) return true
        val h0 = before.rawHeightMeters
        val h1 = after.rawHeightMeters
        if (h0 != null && h1 != null && abs(h0 - h1) > 1e-6) return true
        return false
    }

    private fun formatTerrainSummary(obs: TerrainCellObservation): String =
        "avail=${obs.availability},level=${obs.buildLevel},water=${obs.waterPresent},tag=${obs.terrainTag}"

    private fun mergeTargetSets(a: BlueprintTargetSet, b: BlueprintTargetSet): BlueprintTargetSet {
        val mergedExtra = when {
            a.extraAttributes == null && b.extraAttributes == null -> null
            else -> a.extraAttributes.orEmpty() + b.extraAttributes.orEmpty()
        }
        return BlueprintTargetSet(
            buildLevel = a.buildLevel ?: b.buildLevel,
            waterPresent = a.waterPresent ?: b.waterPresent,
            terrainTag = a.terrainTag ?: b.terrainTag,
            catalogId = a.catalogId ?: b.catalogId,
            rotationDeg = a.rotationDeg ?: b.rotationDeg,
            extraAttributes = mergedExtra,
        )
    }

    private fun hasSameRelativeShape(
        actualFootprint: Set<WorldCell>,
        actualAnchor: WorldCell,
        expectedFootprint: Set<WorldCell>,
        expectedAnchor: WorldCell,
    ): Boolean {
        val actualRel = actualFootprint.map { WorldCell(it.gx - actualAnchor.gx, it.gz - actualAnchor.gz) }.toSet()
        val expectedRel = expectedFootprint.map { WorldCell(it.gx - expectedAnchor.gx, it.gz - expectedAnchor.gz) }.toSet()
        return actualRel == expectedRel
    }

    private fun computeSatisfiedTargetIds(
        blueprint: BlueprintDocument,
        terrainDiffs: List<TerrainCellDiffItem>,
        objectDiffs: List<ObjectTargetDiffItem>,
    ): Set<String> {
        val satisfied = HashSet<String>()
        val terrainStatesByTarget = HashMap<String, MutableList<TargetProgressState>>()
        for (item in terrainDiffs) {
            for (tid in item.targetIds) {
                terrainStatesByTarget.getOrPut(tid) { mutableListOf() } += item.state
            }
        }
        val objectDiffById = objectDiffs.associateBy { it.targetId }
        for (target in blueprint.targets) {
            val isSatisfied = when (target.kind) {
                BlueprintContractConstants.TARGET_KIND_TERRAIN -> {
                    val states = terrainStatesByTarget[target.id].orEmpty()
                    states.isNotEmpty() && states.all {
                        it == TargetProgressState.ALREADY_PRESENT || it == TargetProgressState.VERIFIED
                    }
                }
                BlueprintContractConstants.TARGET_KIND_OBJECT -> {
                    val st = objectDiffById[target.id]?.state
                    st == TargetProgressState.ALREADY_PRESENT || st == TargetProgressState.VERIFIED
                }
                else -> false
            }
            if (isSatisfied) satisfied += target.id
        }
        return satisfied
    }
}
