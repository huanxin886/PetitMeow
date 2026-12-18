package com.aliothmoon.maafw.blueprint

import kotlin.math.abs
import kotlin.math.ceil
import kotlin.math.floor
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min
import kotlin.math.sqrt

/**
 * 建设视角离线影子选格准备模块（B1/B3 离线算法准备，零触控生成）。
 *
 * 设计边界与不变量：
 * 1. 纯离线预测：绝不持有触控通道，绝不向设备发送点击或拖动指令，仅返回可审计的预测格或明确拒识原因。
 * 2. 坐标契约与 `world-cell-v1` 严格一致：离散落格向负无穷 `floor`，绝不向零截断，画布外/地图外点先拒识绝不吸附边缘。
 * 3. 局部同高平面假设：至少 4 个分散非共线地面控制点做 Hartley 归一化 DLT 单应估计，并由至少 2 个独立检验点核验残差 <= 0.25 格。
 * 4. 严格失效守卫：仅区块相位无绝对地标（可能整体错 16 格）、镜头/缩放/分辨率/层高/虚拟屏代次/画布变更均强制拒识。
 */
const val CAMERA_SHADOW_COORDINATE_VERSION: String = "world-cell-v1"

/** 离线默认地图参数（仅作单元测试样本，实机必须动态读取快照）。 */
data class CameraShadowGridSpec(
    val coordinateVersion: String = CAMERA_SHADOW_COORDINATE_VERSION,
    val gxMin: Int = 320,
    val gzMin: Int = 128,
    val width: Int = 208,
    val height: Int = 144,
    val originGx: Int = 416,
    val originGz: Int = 208,
    val metersPerCell: Double = 0.6,
) {
    fun isValid(): Boolean =
        coordinateVersion == CAMERA_SHADOW_COORDINATE_VERSION &&
            width > 0 &&
            height > 0 &&
            metersPerCell.isFinite() &&
            metersPerCell > 0.0

    fun containsDiscreteCell(gx: Int, gz: Int): Boolean =
        gx >= gxMin && gx < gxMin + width && gz >= gzMin && gz < gzMin + height

    fun containsContinuousWorldCell(worldCellX: Double, worldCellZ: Double): Boolean {
        if (!worldCellX.isFinite() || !worldCellZ.isFinite()) return false
        return worldCellX >= gxMin.toDouble() &&
            worldCellX < (gxMin + width).toDouble() &&
            worldCellZ >= gzMin.toDouble() &&
            worldCellZ < (gzMin + height).toDouble()
    }

    /** 连续世界米制坐标 -> 连续世界格坐标（与 `world-cell-v1` 一致）。 */
    fun worldMetersToContinuousCell(worldX: Double, worldZ: Double): Pair<Double, Double> =
        (worldX / metersPerCell + originGx) to (worldZ / metersPerCell + originGz)

    /** 连续世界格坐标 -> 离散世界格（向负无穷 floor，越界返回 null，绝不吸附边缘）。 */
    fun continuousCellToDiscrete(worldCellX: Double, worldCellZ: Double): CameraWorldCell? {
        if (!containsContinuousWorldCell(worldCellX, worldCellZ)) return null
        val gx = floor(worldCellX).toInt()
        val gz = floor(worldCellZ).toInt()
        if (!containsDiscreteCell(gx, gz)) return null
        return CameraWorldCell(gx = gx, gz = gz)
    }

    /** 离散世界格 -> 画布列号 `col = gx - gxMin`。 */
    fun cellToCanvasCol(gx: Int): Int = gx - gxMin

    /** 离散世界格 -> 画布行号 `row = gzMin + H - 1 - gz`。 */
    fun cellToCanvasRow(gz: Int): Int = gzMin + height - 1 - gz

    /** 离散世界格 -> 格心米制坐标 `((gx - originGx + 0.5) * s, (gz - originGz + 0.5) * s)`。 */
    fun cellToWorldCenterMeters(cell: CameraWorldCell): Pair<Double, Double> =
        ((cell.gx - originGx + 0.5) * metersPerCell) to ((cell.gz - originGz + 0.5) * metersPerCell)

    /** 连续世界米制坐标 -> 连续画布边界 `(u, v)`。 */
    fun worldMetersToCanvasContinuous(worldX: Double, worldZ: Double): Pair<Double, Double> =
        (worldX / metersPerCell + originGx - gxMin) to
            (gzMin + height - (worldZ / metersPerCell + originGz))
}

/** 离散世界格坐标 `(gx, gz)`。 */
data class CameraWorldCell(
    val gx: Int,
    val gz: Int,
)

/** 虚拟屏像素坐标 `(x, y)`。 */
data class CameraScreenPoint(
    val x: Double,
    val y: Double,
) {
    fun isFinite(): Boolean = x.isFinite() && y.isFinite()
}

/**
 * 有效画布区域（半开区间 `[left, left + width) × [top, top + height)`）。
 * 黑边区域或负坐标点必须先拒识，绝不钳位到合法边缘。
 */
data class CameraViewportRect(
    val left: Double,
    val top: Double,
    val width: Double,
    val height: Double,
) {
    fun isValid(): Boolean =
        left.isFinite() &&
            top.isFinite() &&
            width.isFinite() &&
            height.isFinite() &&
            left >= 0.0 &&
            top >= 0.0 &&
            width > 0.0 &&
            height > 0.0

    fun contains(point: CameraScreenPoint): Boolean =
        point.isFinite() &&
            point.x >= left &&
            point.x < left + width &&
            point.y >= top &&
            point.y < top + height

    fun fitsWithinFrame(frameWidth: Int, frameHeight: Int): Boolean =
        isValid() &&
            left + width <= frameWidth.toDouble() + 1.0e-9 &&
            top + height <= frameHeight.toDouble() + 1.0e-9
}

/** 地面参照锚定模式：仅区块相位无绝对地标时可能整体错 16 格，必须强制拒识。 */
enum class CameraAnchorMode {
    ABSOLUTE_LANDMARK,
    CHUNK_PHASE_ONLY,
}

/** 同高局部平面上的地面对应点（屏幕像素 <-> 连续世界格）。 */
data class CameraGroundControlPoint(
    val pointId: String,
    val screen: CameraScreenPoint,
    val worldCellX: Double,
    val worldCellZ: Double,
    val elevationLevel: Int,
) {
    companion object {
        /** 以离散世界格格心 `(gx + 0.5, gz + 0.5)` 构造地面对应点。 */
        fun atCellCenter(
            pointId: String,
            screen: CameraScreenPoint,
            cell: CameraWorldCell,
            elevationLevel: Int,
        ): CameraGroundControlPoint = CameraGroundControlPoint(
            pointId = pointId,
            screen = screen,
            worldCellX = cell.gx + 0.5,
            worldCellZ = cell.gz + 0.5,
            elevationLevel = elevationLevel,
        )
    }
}

/**
 * 建设视角会话上下文。
 * 任一显示/镜头/缩放/分辨率/层高/画布/坐标版本变更都会立即作废旧标定，强制重新标定。
 */
data class CameraSessionContext(
    val displayId: Int,
    val displayGeneration: Long,
    val frameWidth: Int,
    val frameHeight: Int,
    val activeCanvas: CameraViewportRect = CameraViewportRect(
        left = 0.0,
        top = 0.0,
        width = frameWidth.toDouble(),
        height = frameHeight.toDouble(),
    ),
    val cameraPoseRevision: Long,
    val zoomLevel: Double,
    val elevationLevel: Int,
    val coordinateVersion: String = CAMERA_SHADOW_COORDINATE_VERSION,
)

/** 强制拒识原因枚举（每类边界与异常均有确定原因，绝不伪造选格）。 */
enum class CameraShadowRejectionReason {
    INVALID_VIRTUAL_DISPLAY,
    INSUFFICIENT_CALIBRATION_POINTS,
    INSUFFICIENT_VERIFICATION_POINTS,
    COLLINEAR_OR_ILL_CONDITIONED,
    CHUNK_PHASE_ONLY_NO_ABSOLUTE_LANDMARK,
    CALIBRATION_INVALIDATED,
    VERIFICATION_RESIDUAL_EXCEEDED,
    OUT_OF_ACTIVE_CANVAS,
    OUT_OF_WORLD_BOUNDS,
    DEGENERATE_PROJECTION,
}

/** 标定与拒识阈值配置。 */
data class CameraShadowLocatorConfig(
    val minCalibrationPoints: Int = 4,
    val minVerificationPoints: Int = 2,
    val maxVerificationResidualCells: Double = 0.25,
    val maxDltConditionNumber: Double = 1.0e4,
    val maxHomographyConditionNumber: Double = 1.0e4,
    val minCovarianceDispersionRatio: Double = 1.0e-3,
    val minNormalizedTriangleArea: Double = 0.02,
    val zoomTolerance: Double = 1.0e-6,
    val homogeneousWEpsilon: Double = 1.0e-6,
    val duplicateScreenEpsilonPx: Double = 1.0e-3,
    val duplicateWorldEpsilonCells: Double = 1.0e-4,
)

/** 齐次投影中间结果。 */
data class CameraProjectedWorldPoint(
    val worldCellX: Double,
    val worldCellZ: Double,
    val homogeneousW: Double,
)

/** 行优先 3×3 平面单应矩阵（屏幕像素 -> 连续世界格）。 */
data class CameraHomographyMatrix(
    val entries: DoubleArray,
) {
    init {
        require(entries.size == 9) { "Homography matrix must contain exactly 9 entries" }
    }

    fun project(
        screen: CameraScreenPoint,
        wEpsilon: Double = 1.0e-6,
    ): CameraProjectedWorldPoint? {
        if (!screen.isFinite()) return null
        val x = screen.x
        val y = screen.y
        val w = entries[6] * x + entries[7] * y + entries[8]
        if (!w.isFinite() || w <= wEpsilon) return null
        val u = (entries[0] * x + entries[1] * y + entries[2]) / w
        val v = (entries[3] * x + entries[4] * y + entries[5]) / w
        if (!u.isFinite() || !v.isFinite()) return null
        return CameraProjectedWorldPoint(
            worldCellX = u,
            worldCellZ = v,
            homogeneousW = w,
        )
    }

    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is CameraHomographyMatrix) return false
        return entries.contentEquals(other.entries)
    }

    override fun hashCode(): Int = entries.contentHashCode()
}

/** 单个独立检验点的投影残差明细。 */
data class CameraVerificationResidual(
    val pointId: String,
    val predictedWorldCellX: Double,
    val predictedWorldCellZ: Double,
    val absErrorX: Double,
    val absErrorZ: Double,
    val euclideanErrorCells: Double,
)

/** 通过全部拒识守卫后的局部平面单应标定快照。 */
data class CameraShadowCalibration(
    val session: CameraSessionContext,
    val gridSpec: CameraShadowGridSpec,
    val anchorMode: CameraAnchorMode,
    val homography: CameraHomographyMatrix,
    val dltConditionNumber: Double,
    val homographyConditionNumber: Double,
    val calibrationPointCount: Int,
    val verificationResiduals: List<CameraVerificationResidual>,
    val maxVerificationResidualCells: Double,
    val maxCalibrationResidualCells: Double,
)

/** 标定结果（通过或明确拒识）。 */
sealed interface CameraShadowCalibrationResult {
    data class Accepted(
        val calibration: CameraShadowCalibration,
    ) : CameraShadowCalibrationResult

    data class Rejected(
        val reason: CameraShadowRejectionReason,
        val detail: String,
        val diagnostics: Map<String, Double> = emptyMap(),
    ) : CameraShadowCalibrationResult
}

/** 单次离线影子选格结果（仅输出预测或拒识，零触控生成）。 */
sealed interface CameraShadowPrediction {
    data class Accepted(
        val worldCell: CameraWorldCell,
        val canvasCol: Int,
        val canvasRow: Int,
        val continuousWorldCellX: Double,
        val continuousWorldCellZ: Double,
        val cellCenterMetersX: Double,
        val cellCenterMetersZ: Double,
        val coordinateVersion: String,
        val maxVerificationResidualCells: Double,
        val dltConditionNumber: Double,
    ) : CameraShadowPrediction

    data class Rejected(
        val reason: CameraShadowRejectionReason,
        val detail: String,
    ) : CameraShadowPrediction
}

/** 独立人工核验真值（严禁使用预测结果反填真值）。 */
data class CameraShadowGroundTruth(
    val trueWorldCell: CameraWorldCell,
    val trueContinuousX: Double,
    val trueContinuousZ: Double,
    val truthSource: String,
) {
    companion object {
        fun atCellCenter(
            cell: CameraWorldCell,
            truthSource: String,
        ): CameraShadowGroundTruth = CameraShadowGroundTruth(
            trueWorldCell = cell,
            trueContinuousX = cell.gx + 0.5,
            trueContinuousZ = cell.gz + 0.5,
            truthSource = truthSource,
        )
    }
}

/** B1/B3 分组统计维度键（按分辨率/距离/边缘/重复地形/层高严格分表）。 */
data class CameraShadowBucketKey(
    val resolutionProfile: String,
    val distanceBand: String,
    val edgeRegion: Boolean,
    val repetitiveTerrain: Boolean,
    val elevationLevel: Int,
)

/** 单次试验记录（允许无真值或拒识样本，永不从分母中删除）。 */
data class CameraShadowTrialRecord(
    val sampleId: String,
    val bucket: CameraShadowBucketKey,
    val prediction: CameraShadowPrediction,
    val groundTruth: CameraShadowGroundTruth?,
)

/** 单轴绝对误差分位数与最坏样本统计。 */
data class CameraShadowAxisErrorStats(
    val p50: Double,
    val p95: Double,
    val max: Double,
    val worstSampleId: String,
)

/** 影子测试统计汇总的数据来源（真机实测 vs 合成模拟）。 */
enum class CameraShadowSourceKind {
    REAL_DEVICE,
    SYNTHETIC,
}

/**
 * 严格遵循阶段验收卡口径的统计汇总：
 * - 接受率 = 被接受且带真值数 / 全部带独立真值试验数；另列无真值样本数。
 * - 错格率 = 被接受但格号错误数 / 被接受且带真值数；分母为 0 时记为 null（不可评估）。
 * - 保留原始分母与全部拒绝原因分布，不剔除失败样本。
 * - 绑定分辨率档位（[resolutionProfile]）与数据来源（[sourceKind]），防止跨分辨率或合成数据绕过 B3 门禁。
 */
data class CameraShadowAccuracySummary(
    val totalTrials: Int,
    val trialsWithGroundTruth: Int,
    val trialsWithoutGroundTruth: Int,
    val acceptedWithGroundTruth: Int,
    val rejectedWithGroundTruth: Int,
    val acceptedWithoutGroundTruth: Int,
    val rejectedWithoutGroundTruth: Int,
    val acceptanceRate: Double?,
    val wrongCellCount: Int,
    val wrongCellRate: Double?,
    val axisXError: CameraShadowAxisErrorStats?,
    val axisZError: CameraShadowAxisErrorStats?,
    val rejectionReasonCounts: Map<CameraShadowRejectionReason, Int>,
    val resolutionProfile: String? = null,
    val sourceKind: CameraShadowSourceKind = CameraShadowSourceKind.REAL_DEVICE,
)

/** 全量 + 按分辨率 + 按细分桶的统计报告。 */
data class CameraShadowMetricsReport(
    val overall: CameraShadowAccuracySummary,
    val byResolution: Map<String, CameraShadowAccuracySummary>,
    val byBucket: Map<CameraShadowBucketKey, CameraShadowAccuracySummary>,
)

/** B3 影子测试单分辨率档位放行门槛校验结果。 */
data class CameraShadowB3GateEvaluation(
    val resolutionProfile: String,
    val passed: Boolean,
    val failureReasons: List<String>,
    val sourceKind: CameraShadowSourceKind = CameraShadowSourceKind.REAL_DEVICE,
)

/**
 * 建设视角离线影子定位器（仅标定与预测，零设备连接、零触控生成）。
 *
 * 标定算法采用 Hartley 各向同性归一化 + DLT 线性齐次最小二乘（对 9×9 `A^T A` 做循环 Jacobi 特征分解），
 * 并在几何共线检查、DLT 条件数、单应奇异值条件数与独立检验点残差四层守卫下执行 fail-closed 拒识。
 */
object CameraShadowLocatorPrep {

    /**
     * 使用局部同高平面上的地面控制点估计屏幕到连续世界格的单应变换，并用独立检验点验证。
     */
    fun calibrate(
        session: CameraSessionContext,
        gridSpec: CameraShadowGridSpec,
        anchorMode: CameraAnchorMode,
        calibrationPoints: List<CameraGroundControlPoint>,
        verificationPoints: List<CameraGroundControlPoint>,
        config: CameraShadowLocatorConfig = CameraShadowLocatorConfig(),
    ): CameraShadowCalibrationResult {
        validateSessionAndGrid(session, gridSpec)?.let { return it }

        if (anchorMode != CameraAnchorMode.ABSOLUTE_LANDMARK) {
            return CameraShadowCalibrationResult.Rejected(
                reason = CameraShadowRejectionReason.CHUNK_PHASE_ONLY_NO_ABSOLUTE_LANDMARK,
                detail = "Chunk-phase-only reference lacks absolute landmark and may shift by 16-cell multiples",
            )
        }
        if (calibrationPoints.size < config.minCalibrationPoints) {
            return CameraShadowCalibrationResult.Rejected(
                reason = CameraShadowRejectionReason.INSUFFICIENT_CALIBRATION_POINTS,
                detail = "Calibration requires at least ${config.minCalibrationPoints} points, got ${calibrationPoints.size}",
            )
        }
        if (verificationPoints.size < config.minVerificationPoints) {
            return CameraShadowCalibrationResult.Rejected(
                reason = CameraShadowRejectionReason.INSUFFICIENT_VERIFICATION_POINTS,
                detail = "Verification requires at least ${config.minVerificationPoints} independent points, got ${verificationPoints.size}",
            )
        }

        validatePointCollection(
            points = calibrationPoints,
            role = "calibration",
            session = session,
            gridSpec = gridSpec,
        )?.let { return it }
        validatePointCollection(
            points = verificationPoints,
            role = "verification",
            session = session,
            gridSpec = gridSpec,
        )?.let { return it }

        validateCalibrationDistinctness(calibrationPoints, config)?.let { return it }
        validateVerificationIndependence(calibrationPoints, verificationPoints, config)?.let { return it }

        val screenNorm = normalizePoints(
            xs = DoubleArray(calibrationPoints.size) { calibrationPoints[it].screen.x },
            ys = DoubleArray(calibrationPoints.size) { calibrationPoints[it].screen.y },
        ) ?: return CameraShadowCalibrationResult.Rejected(
            reason = CameraShadowRejectionReason.COLLINEAR_OR_ILL_CONDITIONED,
            detail = "Calibration screen points collapsed to a single point",
        )
        val worldNorm = normalizePoints(
            xs = DoubleArray(calibrationPoints.size) { calibrationPoints[it].worldCellX },
            ys = DoubleArray(calibrationPoints.size) { calibrationPoints[it].worldCellZ },
        ) ?: return CameraShadowCalibrationResult.Rejected(
            reason = CameraShadowRejectionReason.COLLINEAR_OR_ILL_CONDITIONED,
            detail = "Calibration world points collapsed to a single point",
        )

        checkGeometricDispersion(screenNorm, "screen", config)?.let { return it }
        checkGeometricDispersion(worldNorm, "world", config)?.let { return it }

        val dltSolution = solveNormalizedDlt(screenNorm, worldNorm, config)
            ?: return CameraShadowCalibrationResult.Rejected(
                reason = CameraShadowRejectionReason.COLLINEAR_OR_ILL_CONDITIONED,
                detail = "Normalized DLT eigen-decomposition failed to converge cleanly",
            )

        if (dltSolution.dltConditionNumber > config.maxDltConditionNumber) {
            return CameraShadowCalibrationResult.Rejected(
                reason = CameraShadowRejectionReason.COLLINEAR_OR_ILL_CONDITIONED,
                detail = "DLT condition number ${formatDouble(dltSolution.dltConditionNumber)} exceeds limit ${formatDouble(config.maxDltConditionNumber)}",
                diagnostics = mapOf("dltConditionNumber" to dltSolution.dltConditionNumber),
            )
        }
        if (dltSolution.homographyConditionNumber > config.maxHomographyConditionNumber) {
            return CameraShadowCalibrationResult.Rejected(
                reason = CameraShadowRejectionReason.COLLINEAR_OR_ILL_CONDITIONED,
                detail = "Normalized homography condition number ${formatDouble(dltSolution.homographyConditionNumber)} exceeds limit ${formatDouble(config.maxHomographyConditionNumber)}",
                diagnostics = mapOf("homographyConditionNumber" to dltSolution.homographyConditionNumber),
            )
        }

        val homography = denormalizeHomography(
            hNorm = dltSolution.hNorm,
            screenNorm = screenNorm,
            worldNorm = worldNorm,
            anchorScreen = calibrationPoints.first().screen,
        ) ?: return CameraShadowCalibrationResult.Rejected(
            reason = CameraShadowRejectionReason.DEGENERATE_PROJECTION,
            detail = "Denormalized homography has zero Frobenius norm or degenerate orientation",
        )

        // 核验全部标定点的齐次分母方向，避免投影穿过地平线奇点
        var maxCalibrationResidual = 0.0
        for (pt in calibrationPoints) {
            val projected = homography.project(pt.screen, config.homogeneousWEpsilon)
                ?: return CameraShadowCalibrationResult.Rejected(
                    reason = CameraShadowRejectionReason.DEGENERATE_PROJECTION,
                    detail = "Calibration point ${pt.pointId} projects behind camera horizon",
                )
            val err = hypot(projected.worldCellX - pt.worldCellX, projected.worldCellZ - pt.worldCellZ)
            if (err > maxCalibrationResidual) {
                maxCalibrationResidual = err
            }
        }

        // 用未参与拟合的独立检验点核验残差
        val residuals = ArrayList<CameraVerificationResidual>(verificationPoints.size)
        var maxVerificationResidual = 0.0
        for (vp in verificationPoints) {
            val projected = homography.project(vp.screen, config.homogeneousWEpsilon)
                ?: return CameraShadowCalibrationResult.Rejected(
                    reason = CameraShadowRejectionReason.DEGENERATE_PROJECTION,
                    detail = "Verification point ${vp.pointId} projects behind camera horizon",
                )
            val dx = abs(projected.worldCellX - vp.worldCellX)
            val dz = abs(projected.worldCellZ - vp.worldCellZ)
            val euclid = hypot(dx, dz)
            residuals.add(
                CameraVerificationResidual(
                    pointId = vp.pointId,
                    predictedWorldCellX = projected.worldCellX,
                    predictedWorldCellZ = projected.worldCellZ,
                    absErrorX = dx,
                    absErrorZ = dz,
                    euclideanErrorCells = euclid,
                ),
            )
            if (euclid > maxVerificationResidual) {
                maxVerificationResidual = euclid
            }
        }

        if (maxVerificationResidual > config.maxVerificationResidualCells) {
            return CameraShadowCalibrationResult.Rejected(
                reason = CameraShadowRejectionReason.VERIFICATION_RESIDUAL_EXCEEDED,
                detail = "Max verification residual ${formatDouble(maxVerificationResidual)} cells exceeds limit ${formatDouble(config.maxVerificationResidualCells)}",
                diagnostics = mapOf(
                    "maxVerificationResidualCells" to maxVerificationResidual,
                    "dltConditionNumber" to dltSolution.dltConditionNumber,
                ),
            )
        }

        return CameraShadowCalibrationResult.Accepted(
            calibration = CameraShadowCalibration(
                session = session,
                gridSpec = gridSpec,
                anchorMode = anchorMode,
                homography = homography,
                dltConditionNumber = dltSolution.dltConditionNumber,
                homographyConditionNumber = dltSolution.homographyConditionNumber,
                calibrationPointCount = calibrationPoints.size,
                verificationResiduals = residuals,
                maxVerificationResidualCells = maxVerificationResidual,
                maxCalibrationResidualCells = maxCalibrationResidual,
            ),
        )
    }

    /**
     * 基于已核验标定执行单次离线影子预测（绝不生成任何触控事件）。
     */
    fun predict(
        calibration: CameraShadowCalibration,
        currentSession: CameraSessionContext,
        screenPoint: CameraScreenPoint,
        config: CameraShadowLocatorConfig = CameraShadowLocatorConfig(),
    ): CameraShadowPrediction {
        if (currentSession.displayId <= 0 ||
            currentSession.frameWidth <= 0 ||
            currentSession.frameHeight <= 0 ||
            !currentSession.activeCanvas.fitsWithinFrame(currentSession.frameWidth, currentSession.frameHeight)
        ) {
            return CameraShadowPrediction.Rejected(
                reason = CameraShadowRejectionReason.INVALID_VIRTUAL_DISPLAY,
                detail = "Virtual display must satisfy displayId > 0 and valid activeCanvas within frame bounds",
            )
        }

        val mismatch = findSessionInvalidationReason(calibration.session, currentSession, config.zoomTolerance)
        if (mismatch != null) {
            return CameraShadowPrediction.Rejected(
                reason = CameraShadowRejectionReason.CALIBRATION_INVALIDATED,
                detail = mismatch,
            )
        }

        if (calibration.anchorMode != CameraAnchorMode.ABSOLUTE_LANDMARK) {
            return CameraShadowPrediction.Rejected(
                reason = CameraShadowRejectionReason.CHUNK_PHASE_ONLY_NO_ABSOLUTE_LANDMARK,
                detail = "Calibration anchor mode is not ABSOLUTE_LANDMARK",
            )
        }

        if (!currentSession.activeCanvas.contains(screenPoint)) {
            return CameraShadowPrediction.Rejected(
                reason = CameraShadowRejectionReason.OUT_OF_ACTIVE_CANVAS,
                detail = "Screen point (${formatDouble(screenPoint.x)}, ${formatDouble(screenPoint.y)}) lies outside active canvas",
            )
        }

        val projected = calibration.homography.project(screenPoint, config.homogeneousWEpsilon)
            ?: return CameraShadowPrediction.Rejected(
                reason = CameraShadowRejectionReason.DEGENERATE_PROJECTION,
                detail = "Projected point has non-positive homogeneous denominator or non-finite value",
            )

        val discreteCell = calibration.gridSpec.continuousCellToDiscrete(
            worldCellX = projected.worldCellX,
            worldCellZ = projected.worldCellZ,
        ) ?: return CameraShadowPrediction.Rejected(
            reason = CameraShadowRejectionReason.OUT_OF_WORLD_BOUNDS,
            detail = "Projected continuous cell (${formatDouble(projected.worldCellX)}, ${formatDouble(projected.worldCellZ)}) is outside valid world grid bounds",
        )

        val (centerX, centerZ) = calibration.gridSpec.cellToWorldCenterMeters(discreteCell)
        return CameraShadowPrediction.Accepted(
            worldCell = discreteCell,
            canvasCol = calibration.gridSpec.cellToCanvasCol(discreteCell.gx),
            canvasRow = calibration.gridSpec.cellToCanvasRow(discreteCell.gz),
            continuousWorldCellX = projected.worldCellX,
            continuousWorldCellZ = projected.worldCellZ,
            cellCenterMetersX = centerX,
            cellCenterMetersZ = centerZ,
            coordinateVersion = calibration.gridSpec.coordinateVersion,
            maxVerificationResidualCells = calibration.maxVerificationResidualCells,
            dltConditionNumber = calibration.dltConditionNumber,
        )
    }

    /** 按 B3 放行门槛检验单一分辨率档位（720P 或 1080P）的汇总指标。 */
    fun evaluateB3ResolutionGate(
        resolutionProfile: String,
        summary: CameraShadowAccuracySummary,
        minGroundTruthTrials: Int = 100,
        minAcceptanceRate: Double = 0.90,
        maxAxisP95Cells: Double = 0.25,
    ): CameraShadowB3GateEvaluation {
        val failures = ArrayList<String>()
        // KT-08：合成模拟数据严禁通过 B3 真机门禁；若汇总绑定了分辨率档位，必须与待校验档位严格一致
        if (summary.sourceKind != CameraShadowSourceKind.REAL_DEVICE) {
            failures.add("Shadow summary sourceKind=${summary.sourceKind} is not REAL_DEVICE; synthetic data cannot pass B3 gate")
        }
        val boundProfile = summary.resolutionProfile?.trim()?.takeIf { it.isNotEmpty() }
        if (boundProfile != null && !boundProfile.equals(resolutionProfile.trim(), ignoreCase = true)) {
            failures.add("Shadow summary resolutionProfile '$boundProfile' does not match gate profile '$resolutionProfile'")
        }
        if (summary.trialsWithGroundTruth < minGroundTruthTrials) {
            failures.add("Ground-truth trials ${summary.trialsWithGroundTruth} < $minGroundTruthTrials")
        }
        if (summary.wrongCellCount > 0) {
            failures.add("Accepted wrong-cell count ${summary.wrongCellCount} > 0")
        }
        val accRate = summary.acceptanceRate
        if (accRate == null || accRate < minAcceptanceRate) {
            failures.add("Acceptance rate ${accRate?.let(::formatDouble) ?: "N/A"} < ${formatDouble(minAcceptanceRate)}")
        }
        val xP95 = summary.axisXError?.p95
        if (xP95 == null || xP95 > maxAxisP95Cells) {
            failures.add("Axis X P95 ${xP95?.let(::formatDouble) ?: "N/A"} > ${formatDouble(maxAxisP95Cells)}")
        }
        val zP95 = summary.axisZError?.p95
        if (zP95 == null || zP95 > maxAxisP95Cells) {
            failures.add("Axis Z P95 ${zP95?.let(::formatDouble) ?: "N/A"} > ${formatDouble(maxAxisP95Cells)}")
        }
        return CameraShadowB3GateEvaluation(
            resolutionProfile = resolutionProfile,
            passed = failures.isEmpty(),
            failureReasons = failures,
            sourceKind = summary.sourceKind,
        )
    }

    private fun validateSessionAndGrid(
        session: CameraSessionContext,
        gridSpec: CameraShadowGridSpec,
    ): CameraShadowCalibrationResult.Rejected? {
        if (!gridSpec.isValid()) {
            return CameraShadowCalibrationResult.Rejected(
                reason = CameraShadowRejectionReason.CALIBRATION_INVALIDATED,
                detail = "Invalid world grid specification or unsupported coordinateVersion=${gridSpec.coordinateVersion}",
            )
        }
        if (session.displayId <= 0 ||
            session.frameWidth <= 0 ||
            session.frameHeight <= 0 ||
            !session.activeCanvas.fitsWithinFrame(session.frameWidth, session.frameHeight) ||
            !session.zoomLevel.isFinite() ||
            session.zoomLevel <= 0.0
        ) {
            return CameraShadowCalibrationResult.Rejected(
                reason = CameraShadowRejectionReason.INVALID_VIRTUAL_DISPLAY,
                detail = "Virtual display session invalid (displayId=${session.displayId}, frame=${session.frameWidth}x${session.frameHeight})",
            )
        }
        if (session.coordinateVersion != gridSpec.coordinateVersion) {
            return CameraShadowCalibrationResult.Rejected(
                reason = CameraShadowRejectionReason.CALIBRATION_INVALIDATED,
                detail = "Session coordinateVersion=${session.coordinateVersion} mismatches gridSpec=${gridSpec.coordinateVersion}",
            )
        }
        return null
    }

    private fun validatePointCollection(
        points: List<CameraGroundControlPoint>,
        role: String,
        session: CameraSessionContext,
        gridSpec: CameraShadowGridSpec,
    ): CameraShadowCalibrationResult.Rejected? {
        for (pt in points) {
            if (!pt.screen.isFinite() || !pt.worldCellX.isFinite() || !pt.worldCellZ.isFinite()) {
                return CameraShadowCalibrationResult.Rejected(
                    reason = CameraShadowRejectionReason.DEGENERATE_PROJECTION,
                    detail = "Non-finite coordinates on $role point ${pt.pointId}",
                )
            }
            if (pt.elevationLevel != session.elevationLevel) {
                return CameraShadowCalibrationResult.Rejected(
                    reason = CameraShadowRejectionReason.CALIBRATION_INVALIDATED,
                    detail = "Point ${pt.pointId} elevationLevel=${pt.elevationLevel} mismatches session elevationLevel=${session.elevationLevel}",
                )
            }
            if (!session.activeCanvas.contains(pt.screen)) {
                return CameraShadowCalibrationResult.Rejected(
                    reason = CameraShadowRejectionReason.OUT_OF_ACTIVE_CANVAS,
                    detail = "Point ${pt.pointId} screen (${formatDouble(pt.screen.x)}, ${formatDouble(pt.screen.y)}) lies outside active canvas",
                )
            }
            if (!gridSpec.containsContinuousWorldCell(pt.worldCellX, pt.worldCellZ)) {
                return CameraShadowCalibrationResult.Rejected(
                    reason = CameraShadowRejectionReason.OUT_OF_WORLD_BOUNDS,
                    detail = "Point ${pt.pointId} world cell (${formatDouble(pt.worldCellX)}, ${formatDouble(pt.worldCellZ)}) lies outside grid bounds",
                )
            }
        }
        return null
    }

    private fun validateCalibrationDistinctness(
        points: List<CameraGroundControlPoint>,
        config: CameraShadowLocatorConfig,
    ): CameraShadowCalibrationResult.Rejected? {
        for (i in points.indices) {
            for (j in i + 1 until points.size) {
                val a = points[i]
                val b = points[j]
                val sameId = a.pointId == b.pointId
                val screenDist = hypot(a.screen.x - b.screen.x, a.screen.y - b.screen.y)
                val worldDist = hypot(a.worldCellX - b.worldCellX, a.worldCellZ - b.worldCellZ)
                if (sameId ||
                    screenDist <= config.duplicateScreenEpsilonPx ||
                    worldDist <= config.duplicateWorldEpsilonCells
                ) {
                    return CameraShadowCalibrationResult.Rejected(
                        reason = CameraShadowRejectionReason.COLLINEAR_OR_ILL_CONDITIONED,
                        detail = "Duplicate or coinciding calibration points: ${a.pointId} and ${b.pointId}",
                    )
                }
            }
        }
        return null
    }

    private fun validateVerificationIndependence(
        calibrationPoints: List<CameraGroundControlPoint>,
        verificationPoints: List<CameraGroundControlPoint>,
        config: CameraShadowLocatorConfig,
    ): CameraShadowCalibrationResult.Rejected? {
        val seenVerifyIds = HashSet<String>(verificationPoints.size)
        for (i in verificationPoints.indices) {
            val vp = verificationPoints[i]
            if (!seenVerifyIds.add(vp.pointId)) {
                return CameraShadowCalibrationResult.Rejected(
                    reason = CameraShadowRejectionReason.INSUFFICIENT_VERIFICATION_POINTS,
                    detail = "Duplicate verification point id: ${vp.pointId}",
                )
            }
            for (j in i + 1 until verificationPoints.size) {
                val other = verificationPoints[j]
                val screenDist = hypot(vp.screen.x - other.screen.x, vp.screen.y - other.screen.y)
                val worldDist = hypot(vp.worldCellX - other.worldCellX, vp.worldCellZ - other.worldCellZ)
                if (screenDist <= config.duplicateScreenEpsilonPx ||
                    worldDist <= config.duplicateWorldEpsilonCells
                ) {
                    return CameraShadowCalibrationResult.Rejected(
                        reason = CameraShadowRejectionReason.INSUFFICIENT_VERIFICATION_POINTS,
                        detail = "Verification points ${vp.pointId} and ${other.pointId} are not distinct",
                    )
                }
            }
            for (cp in calibrationPoints) {
                val screenDist = hypot(vp.screen.x - cp.screen.x, vp.screen.y - cp.screen.y)
                val worldDist = hypot(vp.worldCellX - cp.worldCellX, vp.worldCellZ - cp.worldCellZ)
                if (vp.pointId == cp.pointId ||
                    screenDist <= config.duplicateScreenEpsilonPx ||
                    worldDist <= config.duplicateWorldEpsilonCells
                ) {
                    return CameraShadowCalibrationResult.Rejected(
                        reason = CameraShadowRejectionReason.INSUFFICIENT_VERIFICATION_POINTS,
                        detail = "Verification point ${vp.pointId} overlaps calibration point ${cp.pointId}",
                    )
                }
            }
        }
        return null
    }

    private fun findSessionInvalidationReason(
        calibrated: CameraSessionContext,
        current: CameraSessionContext,
        zoomTolerance: Double,
    ): String? {
        if (calibrated.coordinateVersion != current.coordinateVersion) {
            return "Coordinate version changed from ${calibrated.coordinateVersion} to ${current.coordinateVersion}"
        }
        if (calibrated.displayId != current.displayId) {
            return "Virtual displayId changed from ${calibrated.displayId} to ${current.displayId}"
        }
        if (calibrated.displayGeneration != current.displayGeneration) {
            return "Virtual display generation changed from ${calibrated.displayGeneration} to ${current.displayGeneration}"
        }
        if (calibrated.frameWidth != current.frameWidth || calibrated.frameHeight != current.frameHeight) {
            return "Resolution changed from ${calibrated.frameWidth}x${calibrated.frameHeight} to ${current.frameWidth}x${current.frameHeight}"
        }
        if (calibrated.activeCanvas != current.activeCanvas) {
            return "Active canvas viewport changed"
        }
        if (calibrated.cameraPoseRevision != current.cameraPoseRevision) {
            return "Camera pose revision changed from ${calibrated.cameraPoseRevision} to ${current.cameraPoseRevision}"
        }
        if (abs(calibrated.zoomLevel - current.zoomLevel) > zoomTolerance) {
            return "Zoom level changed from ${formatDouble(calibrated.zoomLevel)} to ${formatDouble(current.zoomLevel)}"
        }
        if (calibrated.elevationLevel != current.elevationLevel) {
            return "Elevation level changed from ${calibrated.elevationLevel} to ${current.elevationLevel}"
        }
        return null
    }

    private class NormalizedPointSet(
        val meanX: Double,
        val meanY: Double,
        val scale: Double,
        val normX: DoubleArray,
        val normY: DoubleArray,
    )

    private fun normalizePoints(xs: DoubleArray, ys: DoubleArray): NormalizedPointSet? {
        val n = xs.size
        var sumX = 0.0
        var sumY = 0.0
        for (i in 0 until n) {
            sumX += xs[i]
            sumY += ys[i]
        }
        val meanX = sumX / n
        val meanY = sumY / n
        var sumDist = 0.0
        for (i in 0 until n) {
            sumDist += hypot(xs[i] - meanX, ys[i] - meanY)
        }
        val meanDist = sumDist / n
        if (!meanDist.isFinite() || meanDist <= 1.0e-9) return null
        val scale = sqrt(2.0) / meanDist
        val normX = DoubleArray(n) { (xs[it] - meanX) * scale }
        val normY = DoubleArray(n) { (ys[it] - meanY) * scale }
        return NormalizedPointSet(meanX, meanY, scale, normX, normY)
    }

    /**
     * 几何分散度与非共线检查：
     * - 2×2 协方差特征值比过小说明点集近似退化为一条直线；
     * - 恰好 4 点时任意 3 点共线均无法唯一确定射影单应，直接拒识；多于 4 点时要求存在足够大非退化三角形。
     */
    private fun checkGeometricDispersion(
        norm: NormalizedPointSet,
        spaceName: String,
        config: CameraShadowLocatorConfig,
    ): CameraShadowCalibrationResult.Rejected? {
        val n = norm.normX.size
        var cxx = 0.0
        var cyy = 0.0
        var cxy = 0.0
        for (i in 0 until n) {
            val x = norm.normX[i]
            val y = norm.normY[i]
            cxx += x * x
            cyy += y * y
            cxy += x * y
        }
        cxx /= n
        cyy /= n
        cxy /= n
        val trace = cxx + cyy
        val disc = hypot(cxx - cyy, 2.0 * cxy)
        val lambdaMax = 0.5 * (trace + disc)
        val lambdaMin = max(0.0, 0.5 * (trace - disc))
        val ratio = if (lambdaMax <= 1.0e-12) 0.0 else lambdaMin / lambdaMax
        if (ratio < config.minCovarianceDispersionRatio) {
            return CameraShadowCalibrationResult.Rejected(
                reason = CameraShadowRejectionReason.COLLINEAR_OR_ILL_CONDITIONED,
                detail = "Calibration points are nearly collinear in $spaceName space (dispersionRatio=${formatDouble(ratio)})",
                diagnostics = mapOf("${spaceName}DispersionRatio" to ratio),
            )
        }

        if (n == 4) {
            var minTriArea = Double.POSITIVE_INFINITY
            for (i in 0 until 4) {
                for (j in i + 1 until 4) {
                    for (k in j + 1 until 4) {
                        val area = triangleArea(
                            norm.normX[i], norm.normY[i],
                            norm.normX[j], norm.normY[j],
                            norm.normX[k], norm.normY[k],
                        )
                        if (area < minTriArea) minTriArea = area
                    }
                }
            }
            if (minTriArea < config.minNormalizedTriangleArea) {
                return CameraShadowCalibrationResult.Rejected(
                    reason = CameraShadowRejectionReason.COLLINEAR_OR_ILL_CONDITIONED,
                    detail = "At least 3 of 4 calibration points are nearly collinear in $spaceName space (minTriArea=${formatDouble(minTriArea)})",
                    diagnostics = mapOf("${spaceName}MinTriArea" to minTriArea),
                )
            }
        } else {
            var maxTriArea = 0.0
            for (i in 0 until n) {
                for (j in i + 1 until n) {
                    for (k in j + 1 until n) {
                        val area = triangleArea(
                            norm.normX[i], norm.normY[i],
                            norm.normX[j], norm.normY[j],
                            norm.normX[k], norm.normY[k],
                        )
                        if (area > maxTriArea) maxTriArea = area
                    }
                }
            }
            if (maxTriArea < config.minNormalizedTriangleArea) {
                return CameraShadowCalibrationResult.Rejected(
                    reason = CameraShadowRejectionReason.COLLINEAR_OR_ILL_CONDITIONED,
                    detail = "All calibration point triplets are nearly collinear in $spaceName space (maxTriArea=${formatDouble(maxTriArea)})",
                    diagnostics = mapOf("${spaceName}MaxTriArea" to maxTriArea),
                )
            }
        }
        return null
    }

    private fun triangleArea(
        x1: Double,
        y1: Double,
        x2: Double,
        y2: Double,
        x3: Double,
        y3: Double,
    ): Double = 0.5 * abs((x2 - x1) * (y3 - y1) - (y2 - y1) * (x3 - x1))

    private class DltSolution(
        val hNorm: DoubleArray,
        val dltConditionNumber: Double,
        val homographyConditionNumber: Double,
    )

    private fun solveNormalizedDlt(
        screenNorm: NormalizedPointSet,
        worldNorm: NormalizedPointSet,
        config: CameraShadowLocatorConfig,
    ): DltSolution? {
        val n = screenNorm.normX.size
        // 构造 9×9 对称半正定矩阵 M = A^T A，最小特征值对应的特征向量即归一化 DLT 解
        val gram = Array(9) { DoubleArray(9) }
        val row1 = DoubleArray(9)
        val row2 = DoubleArray(9)
        for (i in 0 until n) {
            val x = screenNorm.normX[i]
            val y = screenNorm.normY[i]
            val u = worldNorm.normX[i]
            val v = worldNorm.normY[i]

            row1[0] = -x; row1[1] = -y; row1[2] = -1.0
            row1[3] = 0.0; row1[4] = 0.0; row1[5] = 0.0
            row1[6] = u * x; row1[7] = u * y; row1[8] = u

            row2[0] = 0.0; row2[1] = 0.0; row2[2] = 0.0
            row2[3] = -x; row2[4] = -y; row2[5] = -1.0
            row2[6] = v * x; row2[7] = v * y; row2[8] = v

            accumulateOuterProduct(gram, row1)
            accumulateOuterProduct(gram, row2)
        }

        val eigen = jacobiSymmetricEigen(gram, maxSweeps = 80) ?: return null
        val order = (0 until 9).sortedByDescending { eigen.eigenvalues[it] }
        val sigma0 = sqrt(max(0.0, eigen.eigenvalues[order[0]]))
        val sigma7 = sqrt(max(0.0, eigen.eigenvalues[order[7]]))
        val dltCond = if (sigma7 <= 1.0e-10) Double.POSITIVE_INFINITY else sigma0 / sigma7

        val minIdx = order[8]
        val hNorm = DoubleArray(9) { r -> eigen.eigenvectors[r][minIdx] }

        // 对 3×3 归一化单应 H_norm^T H_norm 求奇异值条件数，阻断奇异/退化射影矩阵
        val hGram = Array(3) { DoubleArray(3) }
        for (r in 0 until 3) {
            for (c in 0 until 3) {
                var sum = 0.0
                for (k in 0 until 3) {
                    sum += hNorm[k * 3 + r] * hNorm[k * 3 + c]
                }
                hGram[r][c] = sum
            }
        }
        val hEigen = jacobiSymmetricEigen(hGram, maxSweeps = 40) ?: return null
        val hOrder = (0 until 3).sortedByDescending { hEigen.eigenvalues[it] }
        val hs0 = sqrt(max(0.0, hEigen.eigenvalues[hOrder[0]]))
        val hs2 = sqrt(max(0.0, hEigen.eigenvalues[hOrder[2]]))
        val hCond = if (hs2 <= 1.0e-10) Double.POSITIVE_INFINITY else hs0 / hs2

        if (!dltCond.isFinite() && dltCond != Double.POSITIVE_INFINITY) return null
        if (!hCond.isFinite() && hCond != Double.POSITIVE_INFINITY) return null
        // 将无穷大条件数留给上层阈值判断统一返回 COLLINEAR_OR_ILL_CONDITIONED
        val clampedDltCond = if (dltCond.isInfinite()) config.maxDltConditionNumber * 100.0 + 1.0 else dltCond
        val clampedHCond = if (hCond.isInfinite()) config.maxHomographyConditionNumber * 100.0 + 1.0 else hCond

        return DltSolution(
            hNorm = hNorm,
            dltConditionNumber = clampedDltCond,
            homographyConditionNumber = clampedHCond,
        )
    }

    private fun accumulateOuterProduct(gram: Array<DoubleArray>, row: DoubleArray) {
        for (r in 0 until 9) {
            val vr = row[r]
            if (vr == 0.0) continue
            for (c in r until 9) {
                val prod = vr * row[c]
                gram[r][c] += prod
                if (c != r) {
                    gram[c][r] += prod
                }
            }
        }
    }

    private class SymmetricEigenResult(
        val eigenvalues: DoubleArray,
        val eigenvectors: Array<DoubleArray>,
    )

    /** 实对称矩阵循环 Jacobi 特征分解（9×9 与 3×3 均在微秒级收敛到双精度）。 */
    private fun jacobiSymmetricEigen(
        matrix: Array<DoubleArray>,
        maxSweeps: Int,
    ): SymmetricEigenResult? {
        val n = matrix.size
        val a = Array(n) { r -> matrix[r].copyOf() }
        val v = Array(n) { r -> DoubleArray(n) { c -> if (r == c) 1.0 else 0.0 } }

        for (sweep in 0 until maxSweeps) {
            var maxOffDiag = 0.0
            for (p in 0 until n) {
                for (q in p + 1 until n) {
                    val apq = abs(a[p][q])
                    if (apq > maxOffDiag) maxOffDiag = apq
                }
            }
            if (maxOffDiag <= 1.0e-14) {
                return SymmetricEigenResult(
                    eigenvalues = DoubleArray(n) { a[it][it] },
                    eigenvectors = v,
                )
            }

            for (p in 0 until n) {
                for (q in p + 1 until n) {
                    val apq = a[p][q]
                    if (abs(apq) <= 1.0e-15) continue
                    val tau = (a[q][q] - a[p][p]) / (2.0 * apq)
                    val t = if (tau >= 0.0) {
                        1.0 / (tau + sqrt(1.0 + tau * tau))
                    } else {
                        -1.0 / (-tau + sqrt(1.0 + tau * tau))
                    }
                    val c = 1.0 / sqrt(1.0 + t * t)
                    val s = t * c

                    a[p][p] -= t * apq
                    a[q][q] += t * apq
                    a[p][q] = 0.0
                    a[q][p] = 0.0

                    for (k in 0 until n) {
                        if (k == p || k == q) continue
                        val akp = a[k][p]
                        val akq = a[k][q]
                        val newKp = c * akp - s * akq
                        val newKq = s * akp + c * akq
                        a[k][p] = newKp
                        a[p][k] = newKp
                        a[k][q] = newKq
                        a[q][k] = newKq
                    }

                    for (k in 0 until n) {
                        val vkp = v[k][p]
                        val vkq = v[k][q]
                        v[k][p] = c * vkp - s * vkq
                        v[k][q] = s * vkp + c * vkq
                    }
                }
            }
        }
        return SymmetricEigenResult(
            eigenvalues = DoubleArray(n) { a[it][it] },
            eigenvectors = v,
        )
    }

    /** `H = T_world^{-1} * H_norm * T_screen`，并按 Frobenius 范数归一化且固定齐次分母为正。 */
    private fun denormalizeHomography(
        hNorm: DoubleArray,
        screenNorm: NormalizedPointSet,
        worldNorm: NormalizedPointSet,
        anchorScreen: CameraScreenPoint,
    ): CameraHomographyMatrix? {
        val sp = screenNorm.scale
        val tScreen = doubleArrayOf(
            sp, 0.0, -sp * screenNorm.meanX,
            0.0, sp, -sp * screenNorm.meanY,
            0.0, 0.0, 1.0,
        )
        val invSq = 1.0 / worldNorm.scale
        val tWorldInv = doubleArrayOf(
            invSq, 0.0, worldNorm.meanX,
            0.0, invSq, worldNorm.meanY,
            0.0, 0.0, 1.0,
        )
        val tmp = multiply3x3(hNorm, tScreen)
        val h = multiply3x3(tWorldInv, tmp)

        var normSq = 0.0
        for (value in h) {
            if (!value.isFinite()) return null
            normSq += value * value
        }
        val frob = sqrt(normSq)
        if (!frob.isFinite() || frob <= 1.0e-12) return null

        val wAnchor = h[6] * anchorScreen.x + h[7] * anchorScreen.y + h[8]
        val sign = if (wAnchor < 0.0) -1.0 else 1.0
        val normalized = DoubleArray(9) { sign * h[it] / frob }
        return CameraHomographyMatrix(normalized)
    }

    private fun multiply3x3(a: DoubleArray, b: DoubleArray): DoubleArray {
        val out = DoubleArray(9)
        for (r in 0 until 3) {
            for (c in 0 until 3) {
                var sum = 0.0
                for (k in 0 until 3) {
                    sum += a[r * 3 + k] * b[k * 3 + c]
                }
                out[r * 3 + c] = sum
            }
        }
        return out
    }

    private fun formatDouble(value: Double): String = "%.4f".format(java.util.Locale.US, value)
}

/**
 * 建设视角选格试验统计口径器。
 * 严格保留原始分母与无真值样本数，支持总览、按分辨率（720P vs 1080P）及按全维度桶分组统计。
 */
class CameraShadowMetricsAccumulator(
    private val sourceKind: CameraShadowSourceKind = CameraShadowSourceKind.REAL_DEVICE,
) {

    private val trials = ArrayList<CameraShadowTrialRecord>()

    fun record(trial: CameraShadowTrialRecord) {
        trials.add(trial)
    }

    fun recordAll(records: Iterable<CameraShadowTrialRecord>) {
        records.forEach(trials::add)
    }

    fun summarize(): CameraShadowMetricsReport {
        val overall = summarizeSubset(trials, resolutionProfile = null, sourceKind = sourceKind)
        val byResolution = trials
            .groupBy { it.bucket.resolutionProfile }
            .mapValues { (profile, list) ->
                summarizeSubset(list, resolutionProfile = profile, sourceKind = sourceKind)
            }
        val byBucket = trials
            .groupBy { it.bucket }
            .mapValues { (bucket, list) ->
                summarizeSubset(list, resolutionProfile = bucket.resolutionProfile, sourceKind = sourceKind)
            }
        return CameraShadowMetricsReport(
            overall = overall,
            byResolution = byResolution,
            byBucket = byBucket,
        )
    }

    companion object {
        fun summarizeSubset(
            records: List<CameraShadowTrialRecord>,
            resolutionProfile: String? = null,
            sourceKind: CameraShadowSourceKind = CameraShadowSourceKind.REAL_DEVICE,
        ): CameraShadowAccuracySummary {
            var withTruth = 0
            var withoutTruth = 0
            var acceptedWithTruth = 0
            var rejectedWithTruth = 0
            var acceptedWithoutTruth = 0
            var rejectedWithoutTruth = 0
            var wrongCellCount = 0

            val xErrors = ArrayList<Pair<Double, String>>()
            val zErrors = ArrayList<Pair<Double, String>>()
            val rejectionCounts = LinkedHashMap<CameraShadowRejectionReason, Int>()

            for (record in records) {
                val truth = record.groundTruth
                val pred = record.prediction
                if (pred is CameraShadowPrediction.Rejected) {
                    rejectionCounts[pred.reason] = (rejectionCounts[pred.reason] ?: 0) + 1
                }
                if (truth == null) {
                    withoutTruth++
                    if (pred is CameraShadowPrediction.Accepted) {
                        acceptedWithoutTruth++
                    } else {
                        rejectedWithoutTruth++
                    }
                } else {
                    withTruth++
                    when (pred) {
                        is CameraShadowPrediction.Accepted -> {
                            acceptedWithTruth++
                            if (pred.worldCell != truth.trueWorldCell) {
                                wrongCellCount++
                            }
                            xErrors.add(abs(pred.continuousWorldCellX - truth.trueContinuousX) to record.sampleId)
                            zErrors.add(abs(pred.continuousWorldCellZ - truth.trueContinuousZ) to record.sampleId)
                        }

                        is CameraShadowPrediction.Rejected -> {
                            rejectedWithTruth++
                        }
                    }
                }
            }

            val acceptanceRate = if (withTruth == 0) {
                null
            } else {
                acceptedWithTruth.toDouble() / withTruth.toDouble()
            }
            val wrongCellRate = if (acceptedWithTruth == 0) {
                null
            } else {
                wrongCellCount.toDouble() / acceptedWithTruth.toDouble()
            }

            val resolvedProfile = resolutionProfile ?: records
                .map { it.bucket.resolutionProfile }
                .distinct()
                .singleOrNull()
            return CameraShadowAccuracySummary(
                totalTrials = records.size,
                trialsWithGroundTruth = withTruth,
                trialsWithoutGroundTruth = withoutTruth,
                acceptedWithGroundTruth = acceptedWithTruth,
                rejectedWithGroundTruth = rejectedWithTruth,
                acceptedWithoutGroundTruth = acceptedWithoutTruth,
                rejectedWithoutGroundTruth = rejectedWithoutTruth,
                acceptanceRate = acceptanceRate,
                wrongCellCount = wrongCellCount,
                wrongCellRate = wrongCellRate,
                axisXError = computeAxisStats(xErrors),
                axisZError = computeAxisStats(zErrors),
                rejectionReasonCounts = rejectionCounts,
                resolutionProfile = resolvedProfile,
                sourceKind = sourceKind,
            )
        }

        private fun computeAxisStats(samples: List<Pair<Double, String>>): CameraShadowAxisErrorStats? {
            if (samples.isEmpty()) return null
            val sortedValues = samples.map { it.first }.sorted()
            val worst = samples.maxBy { it.first }
            return CameraShadowAxisErrorStats(
                p50 = linearPercentile(sortedValues, 0.50),
                p95 = linearPercentile(sortedValues, 0.95),
                max = worst.first,
                worstSampleId = worst.second,
            )
        }

        /** 与离线复测一致的线性插值分位数（`0 <= p <= 1`）。 */
        internal fun linearPercentile(sortedValues: List<Double>, percentile: Double): Double {
            require(sortedValues.isNotEmpty()) { "sortedValues must not be empty" }
            if (sortedValues.size == 1) return sortedValues[0]
            val clamped = min(1.0, max(0.0, percentile))
            val position = clamped * (sortedValues.size - 1)
            val lower = floor(position).toInt()
            val upper = ceil(position).toInt()
            if (lower == upper) return sortedValues[lower]
            val weight = position - lower
            return sortedValues[lower] * (1.0 - weight) + sortedValues[upper] * weight
        }
    }
}
