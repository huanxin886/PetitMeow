package com.aliothmoon.maafw.blueprint

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import kotlin.math.abs
import kotlin.math.cos
import kotlin.math.sin

/**
 * B1/B3 建设视角离线影子选格准备模块单测（纯离线数学与守卫验证，零设备连接、零触控）。
 *
 * 注意：本单测仅验证离线单应估计、强制拒识守卫与统计口径器实现正确性，
 * 不构成 E0～E5 或 B3 真机实测通过证据。
 */
class BlueprintB1CameraHomographyPrepTest {

    private val defaultGridSpec = CameraShadowGridSpec()

    /**
     * 合成三维透视针孔相机（俯视局部水平地面平面 `Y = groundY`），
     * 用于生成带真实透视畸变的 720P / 1080P 离线测试对应点。
     */
    private class SyntheticPerspectiveBuildCamera(
        val frameWidth: Int,
        val frameHeight: Int,
        val activeCanvas: CameraViewportRect = CameraViewportRect(
            left = 0.0,
            top = 0.0,
            width = frameWidth.toDouble(),
            height = frameHeight.toDouble(),
        ),
        private val gridSpec: CameraShadowGridSpec,
        private val cameraWorldCellX: Double = 412.0,
        private val cameraWorldCellZ: Double = 200.0,
        private val cameraHeightCells: Double = 18.0,
        pitchDeg: Double = 50.0,
        yawDeg: Double = 14.0,
        focalScale: Double = 1.05,
    ) {
        private val fx = activeCanvas.width * focalScale
        private val fy = activeCanvas.width * focalScale
        private val cx = activeCanvas.left + activeCanvas.width * 0.5
        private val cy = activeCanvas.top + activeCanvas.height * 0.5

        // 相机朝向北偏东并向下俯视地面
        private val forward: DoubleArray
        private val right: DoubleArray
        private val down: DoubleArray

        init {
            val pitch = Math.toRadians(pitchDeg)
            val yaw = Math.toRadians(yawDeg)
            // 世界坐标：X 向东、Z 向北、Y 向上
            val fxDir = cos(pitch) * sin(yaw)
            val fyDir = -sin(pitch)
            val fzDir = cos(pitch) * cos(yaw)
            forward = normalize3(doubleArrayOf(fxDir, fyDir, fzDir))
            val worldUp = doubleArrayOf(0.0, 1.0, 0.0)
            // right = normalize(forward x worldUp)
            right = normalize3(cross3(forward, worldUp))
            // down = normalize(forward x right) 使图像 Y 轴向下增加
            down = normalize3(cross3(forward, right))
        }

        fun projectWorldCell(
            worldCellX: Double,
            worldCellZ: Double,
            groundHeightCells: Double = 0.0,
        ): CameraScreenPoint {
            val dx = worldCellX - cameraWorldCellX
            val dy = groundHeightCells - cameraHeightCells
            val dz = worldCellZ - cameraWorldCellZ
            val xc = dx * right[0] + dy * right[1] + dz * right[2]
            val yc = dx * down[0] + dy * down[1] + dz * down[2]
            val zc = dx * forward[0] + dy * forward[1] + dz * forward[2]
            require(zc > 1.0e-3) { "Synthetic test point lies behind camera: zc=$zc" }
            return CameraScreenPoint(
                x = cx + fx * (xc / zc),
                y = cy + fy * (yc / zc),
            )
        }

        fun controlPoint(
            pointId: String,
            worldCellX: Double,
            worldCellZ: Double,
            elevationLevel: Int = 0,
            noisePxX: Double = 0.0,
            noisePxY: Double = 0.0,
        ): CameraGroundControlPoint {
            val raw = projectWorldCell(worldCellX, worldCellZ, groundHeightCells = elevationLevel * 2.0)
            return CameraGroundControlPoint(
                pointId = pointId,
                screen = CameraScreenPoint(raw.x + noisePxX, raw.y + noisePxY),
                worldCellX = worldCellX,
                worldCellZ = worldCellZ,
                elevationLevel = elevationLevel,
            )
        }

        fun session(
            displayId: Int = 2,
            displayGeneration: Long = 10L,
            cameraPoseRevision: Long = 1L,
            zoomLevel: Double = 1.0,
            elevationLevel: Int = 0,
        ): CameraSessionContext = CameraSessionContext(
            displayId = displayId,
            displayGeneration = displayGeneration,
            frameWidth = frameWidth,
            frameHeight = frameHeight,
            activeCanvas = activeCanvas,
            cameraPoseRevision = cameraPoseRevision,
            zoomLevel = zoomLevel,
            elevationLevel = elevationLevel,
        )

        private fun cross3(a: DoubleArray, b: DoubleArray): DoubleArray = doubleArrayOf(
            a[1] * b[2] - a[2] * b[1],
            a[2] * b[0] - a[0] * b[2],
            a[0] * b[1] - a[1] * b[0],
        )

        private fun normalize3(v: DoubleArray): DoubleArray {
            val norm = kotlin.math.sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2])
            return doubleArrayOf(v[0] / norm, v[1] / norm, v[2] / norm)
        }
    }

    private fun buildDispersedCalibration4(
        camera: SyntheticPerspectiveBuildCamera,
        elevationLevel: Int = 0,
        noisePx: List<Pair<Double, Double>> = List(4) { 0.0 to 0.0 },
    ): List<CameraGroundControlPoint> {
        val coords = listOf(
            "cal_sw" to (409.5 to 211.5),
            "cal_se" to (419.5 to 212.5),
            "cal_nw" to (411.5 to 221.5),
            "cal_ne" to (422.5 to 220.5),
        )
        return coords.mapIndexed { idx, (id, xz) ->
            camera.controlPoint(
                pointId = id,
                worldCellX = xz.first,
                worldCellZ = xz.second,
                elevationLevel = elevationLevel,
                noisePxX = noisePx[idx].first,
                noisePxY = noisePx[idx].second,
            )
        }
    }

    private fun buildIndependentVerification2(
        camera: SyntheticPerspectiveBuildCamera,
        elevationLevel: Int = 0,
        noisePx: List<Pair<Double, Double>> = List(2) { 0.0 to 0.0 },
    ): List<CameraGroundControlPoint> {
        val coords = listOf(
            "ver_mid_1" to (414.5 to 215.5),
            "ver_mid_2" to (418.5 to 218.5),
        )
        return coords.mapIndexed { idx, (id, xz) ->
            camera.controlPoint(
                pointId = id,
                worldCellX = xz.first,
                worldCellZ = xz.second,
                elevationLevel = elevationLevel,
                noisePxX = noisePx[idx].first,
                noisePxY = noisePx[idx].second,
            )
        }
    }

    @Test
    fun `world-cell-v1 contract matches hand sample and negative floor boundary`() {
        val cell = CameraWorldCell(gx = 407, gz = 227)
        assertEquals(87, defaultGridSpec.cellToCanvasCol(cell.gx))
        assertEquals(44, defaultGridSpec.cellToCanvasRow(cell.gz))

        val (centerX, centerZ) = defaultGridSpec.cellToWorldCenterMeters(cell)
        assertEquals(-5.1, centerX, 1.0e-9)
        assertEquals(11.7, centerZ, 1.0e-9)

        val (u, v) = defaultGridSpec.worldMetersToCanvasContinuous(centerX, centerZ)
        assertEquals(87.5, u, 1.0e-9)
        assertEquals(44.5, v, 1.0e-9)

        // 负世界格坐标必须向负无穷 floor，严禁向零截断
        val negativeGrid = CameraShadowGridSpec(
            gxMin = -10,
            gzMin = -10,
            width = 20,
            height = 20,
            originGx = 0,
            originGz = 0,
        )
        val floored = negativeGrid.continuousCellToDiscrete(-0.2, -1.0001)
        assertEquals(CameraWorldCell(gx = -1, gz = -2), floored)
        // 越界半开边界拒绝而非吸附
        assertNull(negativeGrid.continuousCellToDiscrete(-10.000001, 0.5))
        assertNull(negativeGrid.continuousCellToDiscrete(10.0, 0.5))
    }

    @Test
    fun `ideal 4 plus 2 ground points recover exact world cells in 720p and 1080p`() {
        val resolutions = listOf(1280 to 720, 1920 to 1080)
        val targets = listOf(
            CameraWorldCell(410, 212),
            CameraWorldCell(415, 216),
            CameraWorldCell(417, 214),
            CameraWorldCell(420, 219),
            CameraWorldCell(413, 220),
        )

        for ((width, height) in resolutions) {
            val camera = SyntheticPerspectiveBuildCamera(width, height, gridSpec = defaultGridSpec)
            val session = camera.session()
            val calResult = CameraShadowLocatorPrep.calibrate(
                session = session,
                gridSpec = defaultGridSpec,
                anchorMode = CameraAnchorMode.ABSOLUTE_LANDMARK,
                calibrationPoints = buildDispersedCalibration4(camera),
                verificationPoints = buildIndependentVerification2(camera),
            )
            assertTrue("Expected Accepted calibration for ${width}x$height, got $calResult", calResult is CameraShadowCalibrationResult.Accepted)
            val calibration = (calResult as CameraShadowCalibrationResult.Accepted).calibration
            assertTrue(calibration.maxVerificationResidualCells < 1.0e-6)
            assertEquals(2, calibration.verificationResiduals.size)

            for (target in targets) {
                val screen = camera.projectWorldCell(target.gx + 0.5, target.gz + 0.5)
                val prediction = CameraShadowLocatorPrep.predict(calibration, session, screen)
                assertTrue("Expected Accepted prediction for $target @ ${width}x$height, got $prediction", prediction is CameraShadowPrediction.Accepted)
                val accepted = prediction as CameraShadowPrediction.Accepted
                assertEquals(target, accepted.worldCell)
                assertEquals(defaultGridSpec.cellToCanvasCol(target.gx), accepted.canvasCol)
                assertEquals(defaultGridSpec.cellToCanvasRow(target.gz), accepted.canvasRow)
                assertEquals(CAMERA_SHADOW_COORDINATE_VERSION, accepted.coordinateVersion)
                assertEquals(target.gx + 0.5, accepted.continuousWorldCellX, 1.0e-5)
                assertEquals(target.gz + 0.5, accepted.continuousWorldCellZ, 1.0e-5)
            }
        }
    }

    @Test
    fun `micro noisy 4 plus 2 ground points stay within 0_25 cell residual and recover exact target cells`() {
        val scenarios = listOf(
            Triple(1280, 720, listOf(0.45 to -0.35, -0.40 to 0.30, 0.35 to 0.40, -0.30 to -0.45)),
            Triple(1920, 1080, listOf(0.70 to -0.55, -0.60 to 0.50, 0.55 to 0.65, -0.50 to -0.60)),
        )
        val verifyNoise = listOf(0.35 to -0.25, -0.30 to 0.40)
        val targets = listOf(
            CameraWorldCell(412, 214),
            CameraWorldCell(416, 217),
            CameraWorldCell(419, 215),
            CameraWorldCell(414, 219),
        )

        for ((width, height, calNoise) in scenarios) {
            val camera = SyntheticPerspectiveBuildCamera(width, height, gridSpec = defaultGridSpec)
            val session = camera.session()
            val calResult = CameraShadowLocatorPrep.calibrate(
                session = session,
                gridSpec = defaultGridSpec,
                anchorMode = CameraAnchorMode.ABSOLUTE_LANDMARK,
                calibrationPoints = buildDispersedCalibration4(camera, noisePx = calNoise),
                verificationPoints = buildIndependentVerification2(camera, noisePx = verifyNoise),
            )
            assertTrue("Noisy ${width}x$height calibration should pass within 0.25 cell gate: $calResult", calResult is CameraShadowCalibrationResult.Accepted)
            val calibration = (calResult as CameraShadowCalibrationResult.Accepted).calibration
            assertTrue(calibration.maxVerificationResidualCells <= 0.25)

            for (target in targets) {
                val screen = camera.projectWorldCell(target.gx + 0.5, target.gz + 0.5)
                val pred = CameraShadowLocatorPrep.predict(calibration, session, screen)
                assertTrue(pred is CameraShadowPrediction.Accepted)
                val accepted = pred as CameraShadowPrediction.Accepted
                assertEquals(target, accepted.worldCell)
                assertTrue(abs(accepted.continuousWorldCellX - (target.gx + 0.5)) < 0.20)
                assertTrue(abs(accepted.continuousWorldCellZ - (target.gz + 0.5)) < 0.20)
            }
        }
    }

    @Test
    fun `rejects fewer than 4 calibration points and fewer than 2 independent verification points`() {
        val camera = SyntheticPerspectiveBuildCamera(1280, 720, gridSpec = defaultGridSpec)
        val session = camera.session()
        val cal4 = buildDispersedCalibration4(camera)
        val ver2 = buildIndependentVerification2(camera)

        // 反例 1a：标定点仅 3 个
        val tooFewCal = CameraShadowLocatorPrep.calibrate(
            session = session,
            gridSpec = defaultGridSpec,
            anchorMode = CameraAnchorMode.ABSOLUTE_LANDMARK,
            calibrationPoints = cal4.take(3),
            verificationPoints = ver2,
        )
        assertTrue(tooFewCal is CameraShadowCalibrationResult.Rejected)
        assertEquals(
            CameraShadowRejectionReason.INSUFFICIENT_CALIBRATION_POINTS,
            (tooFewCal as CameraShadowCalibrationResult.Rejected).reason,
        )

        // 反例 1b：独立检验点仅 1 个
        val tooFewVer = CameraShadowLocatorPrep.calibrate(
            session = session,
            gridSpec = defaultGridSpec,
            anchorMode = CameraAnchorMode.ABSOLUTE_LANDMARK,
            calibrationPoints = cal4,
            verificationPoints = ver2.take(1),
        )
        assertTrue(tooFewVer is CameraShadowCalibrationResult.Rejected)
        assertEquals(
            CameraShadowRejectionReason.INSUFFICIENT_VERIFICATION_POINTS,
            (tooFewVer as CameraShadowCalibrationResult.Rejected).reason,
        )

        // 反例 1c：将标定点伪装成检验点，不满足独立检验要求
        val overlappingVer = CameraShadowLocatorPrep.calibrate(
            session = session,
            gridSpec = defaultGridSpec,
            anchorMode = CameraAnchorMode.ABSOLUTE_LANDMARK,
            calibrationPoints = cal4,
            verificationPoints = listOf(ver2[0], cal4[0].copy(pointId = "ver_fake_copy")),
        )
        assertTrue(overlappingVer is CameraShadowCalibrationResult.Rejected)
        assertEquals(
            CameraShadowRejectionReason.INSUFFICIENT_VERIFICATION_POINTS,
            (overlappingVer as CameraShadowCalibrationResult.Rejected).reason,
        )
    }

    @Test
    fun `rejects collinear 3-of-4 collinear and ill-conditioned ground control points`() {
        val camera = SyntheticPerspectiveBuildCamera(1280, 720, gridSpec = defaultGridSpec)
        val session = camera.session()
        val ver2 = buildIndependentVerification2(camera)

        // 反例 2a：全部 4 点严格共线
        val allCollinear = listOf(
            camera.controlPoint("c1", 410.5, 214.5),
            camera.controlPoint("c2", 413.5, 215.5),
            camera.controlPoint("c3", 416.5, 216.5),
            camera.controlPoint("c4", 419.5, 217.5),
        )
        val resAllCollinear = CameraShadowLocatorPrep.calibrate(
            session = session,
            gridSpec = defaultGridSpec,
            anchorMode = CameraAnchorMode.ABSOLUTE_LANDMARK,
            calibrationPoints = allCollinear,
            verificationPoints = ver2,
        )
        assertEquals(
            CameraShadowRejectionReason.COLLINEAR_OR_ILL_CONDITIONED,
            (resAllCollinear as CameraShadowCalibrationResult.Rejected).reason,
        )

        // 反例 2b：4 点中有 3 点共线（射影几何退化，无法唯一确定单应）
        val threeCollinear = listOf(
            camera.controlPoint("t1", 410.5, 212.5),
            camera.controlPoint("t2", 415.5, 212.5),
            camera.controlPoint("t3", 420.5, 212.5),
            camera.controlPoint("t4", 415.5, 220.5),
        )
        val resThreeCollinear = CameraShadowLocatorPrep.calibrate(
            session = session,
            gridSpec = defaultGridSpec,
            anchorMode = CameraAnchorMode.ABSOLUTE_LANDMARK,
            calibrationPoints = threeCollinear,
            verificationPoints = ver2,
        )
        assertEquals(
            CameraShadowRejectionReason.COLLINEAR_OR_ILL_CONDITIONED,
            (resThreeCollinear as CameraShadowCalibrationResult.Rejected).reason,
        )

        // 反例 2c：近似共线的病态细长四边形
        val nearCollinear = listOf(
            camera.controlPoint("n1", 410.5, 215.00),
            camera.controlPoint("n2", 414.5, 215.01),
            camera.controlPoint("n3", 418.5, 215.02),
            camera.controlPoint("n4", 422.5, 215.00),
        )
        val resNearCollinear = CameraShadowLocatorPrep.calibrate(
            session = session,
            gridSpec = defaultGridSpec,
            anchorMode = CameraAnchorMode.ABSOLUTE_LANDMARK,
            calibrationPoints = nearCollinear,
            verificationPoints = ver2,
        )
        assertEquals(
            CameraShadowRejectionReason.COLLINEAR_OR_ILL_CONDITIONED,
            (resNearCollinear as CameraShadowCalibrationResult.Rejected).reason,
        )
    }

    @Test
    fun `rejects chunk-phase-only anchor without absolute landmark`() {
        val camera = SyntheticPerspectiveBuildCamera(1280, 720, gridSpec = defaultGridSpec)
        val session = camera.session()
        val result = CameraShadowLocatorPrep.calibrate(
            session = session,
            gridSpec = defaultGridSpec,
            anchorMode = CameraAnchorMode.CHUNK_PHASE_ONLY,
            calibrationPoints = buildDispersedCalibration4(camera),
            verificationPoints = buildIndependentVerification2(camera),
        )
        assertTrue(result is CameraShadowCalibrationResult.Rejected)
        assertEquals(
            CameraShadowRejectionReason.CHUNK_PHASE_ONLY_NO_ABSOLUTE_LANDMARK,
            (result as CameraShadowCalibrationResult.Rejected).reason,
        )
    }

    @Test
    fun `rejects stale calibration on camera zoom resolution elevation display generation and main display`() {
        val camera = SyntheticPerspectiveBuildCamera(1280, 720, gridSpec = defaultGridSpec)
        val baseSession = camera.session(
            displayId = 2,
            displayGeneration = 10L,
            cameraPoseRevision = 1L,
            zoomLevel = 1.0,
            elevationLevel = 0,
        )
        val calAccepted = CameraShadowLocatorPrep.calibrate(
            session = baseSession,
            gridSpec = defaultGridSpec,
            anchorMode = CameraAnchorMode.ABSOLUTE_LANDMARK,
            calibrationPoints = buildDispersedCalibration4(camera),
            verificationPoints = buildIndependentVerification2(camera),
        ) as CameraShadowCalibrationResult.Accepted
        val calibration = calAccepted.calibration
        val validScreen = camera.projectWorldCell(415.5, 216.5)

        val invalidatedSessions = listOf(
            "cameraPoseRevision" to baseSession.copy(cameraPoseRevision = 2L),
            "zoomLevel" to baseSession.copy(zoomLevel = 1.15),
            "resolution" to baseSession.copy(
                frameWidth = 1920,
                frameHeight = 1080,
                activeCanvas = CameraViewportRect(0.0, 0.0, 1920.0, 1080.0),
            ),
            "elevationLevel" to baseSession.copy(elevationLevel = 1),
            "displayGeneration" to baseSession.copy(displayGeneration = 11L),
            "displayIdChanged" to baseSession.copy(displayId = 3),
        )

        for ((label, mutatedSession) in invalidatedSessions) {
            val pred = CameraShadowLocatorPrep.predict(calibration, mutatedSession, validScreen)
            assertTrue("Expected Rejected for $label, got $pred", pred is CameraShadowPrediction.Rejected)
            assertEquals(
                "Unexpected rejection reason for $label",
                CameraShadowRejectionReason.CALIBRATION_INVALIDATED,
                (pred as CameraShadowPrediction.Rejected).reason,
            )
        }

        // 严禁回退主屏 Display #0
        val mainDisplayPred = CameraShadowLocatorPrep.predict(
            calibration = calibration,
            currentSession = baseSession.copy(displayId = 0),
            screenPoint = validScreen,
        )
        assertEquals(
            CameraShadowRejectionReason.INVALID_VIRTUAL_DISPLAY,
            (mainDisplayPred as CameraShadowPrediction.Rejected).reason,
        )

        // 标定阶段混入不同层高控制点必须拒识
        val mixedElevationCal = buildDispersedCalibration4(camera).toMutableList().apply {
            this[3] = this[3].copy(elevationLevel = 1)
        }
        val mixedResult = CameraShadowLocatorPrep.calibrate(
            session = baseSession,
            gridSpec = defaultGridSpec,
            anchorMode = CameraAnchorMode.ABSOLUTE_LANDMARK,
            calibrationPoints = mixedElevationCal,
            verificationPoints = buildIndependentVerification2(camera),
        )
        assertEquals(
            CameraShadowRejectionReason.CALIBRATION_INVALIDATED,
            (mixedResult as CameraShadowCalibrationResult.Rejected).reason,
        )
    }

    @Test
    fun `rejects calibration when independent verification residual exceeds 0_25 cells`() {
        val camera = SyntheticPerspectiveBuildCamera(1280, 720, gridSpec = defaultGridSpec)
        val session = camera.session()
        val cal4 = buildDispersedCalibration4(camera)
        val ver2 = buildIndependentVerification2(camera)
        // 第二检验点世界坐标偏离 0.60 格（远超 0.25 格门槛）
        val badVer2 = listOf(
            ver2[0],
            ver2[1].copy(worldCellX = ver2[1].worldCellX + 0.60),
        )

        val result = CameraShadowLocatorPrep.calibrate(
            session = session,
            gridSpec = defaultGridSpec,
            anchorMode = CameraAnchorMode.ABSOLUTE_LANDMARK,
            calibrationPoints = cal4,
            verificationPoints = badVer2,
        )
        assertTrue(result is CameraShadowCalibrationResult.Rejected)
        val rejected = result as CameraShadowCalibrationResult.Rejected
        assertEquals(CameraShadowRejectionReason.VERIFICATION_RESIDUAL_EXCEEDED, rejected.reason)
        val residual = rejected.diagnostics["maxVerificationResidualCells"]
        assertNotNull(residual)
        assertTrue(residual!! > 0.25)
    }

    @Test
    fun `rejects predictions outside active canvas letterbox and outside world grid bounds`() {
        // 2400x1080 视图内嵌 1920x1080 有效画布，左右各有 240px 黑边
        val activeCanvas = CameraViewportRect(left = 240.0, top = 0.0, width = 1920.0, height = 1080.0)
        val tightGrid = CameraShadowGridSpec(
            gxMin = 408,
            gzMin = 210,
            width = 16,
            height = 14,
            originGx = 416,
            originGz = 208,
            metersPerCell = 0.6,
        )
        val camera = SyntheticPerspectiveBuildCamera(
            frameWidth = 2400,
            frameHeight = 1080,
            activeCanvas = activeCanvas,
            gridSpec = tightGrid,
        )
        val session = camera.session()
        val calAccepted = CameraShadowLocatorPrep.calibrate(
            session = session,
            gridSpec = tightGrid,
            anchorMode = CameraAnchorMode.ABSOLUTE_LANDMARK,
            calibrationPoints = buildDispersedCalibration4(camera),
            verificationPoints = buildIndependentVerification2(camera),
        ) as CameraShadowCalibrationResult.Accepted
        val calibration = calAccepted.calibration

        // 落在左侧黑边（239.9）与右侧半开边界（2160.0）必须先拒识，绝不吸附
        val leftBlackBar = CameraShadowLocatorPrep.predict(calibration, session, CameraScreenPoint(239.9, 540.0))
        assertEquals(
            CameraShadowRejectionReason.OUT_OF_ACTIVE_CANVAS,
            (leftBlackBar as CameraShadowPrediction.Rejected).reason,
        )
        val rightEdgeExclusive = CameraShadowLocatorPrep.predict(calibration, session, CameraScreenPoint(2160.0, 540.0))
        assertEquals(
            CameraShadowRejectionReason.OUT_OF_ACTIVE_CANVAS,
            (rightEdgeExclusive as CameraShadowPrediction.Rejected).reason,
        )

        // 位于有效画布内但对应世界格越界（gx=407 < gxMin=408；gx=425 >= 424）必须拒识
        val outWestScreen = camera.projectWorldCell(407.2, 215.5)
        assertTrue(activeCanvas.contains(outWestScreen))
        val outWestPred = CameraShadowLocatorPrep.predict(calibration, session, outWestScreen)
        assertEquals(
            CameraShadowRejectionReason.OUT_OF_WORLD_BOUNDS,
            (outWestPred as CameraShadowPrediction.Rejected).reason,
        )

        val outEastScreen = camera.projectWorldCell(424.2, 215.5)
        assertTrue(activeCanvas.contains(outEastScreen))
        val outEastPred = CameraShadowLocatorPrep.predict(calibration, session, outEastScreen)
        assertEquals(
            CameraShadowRejectionReason.OUT_OF_WORLD_BOUNDS,
            (outEastPred as CameraShadowPrediction.Rejected).reason,
        )
    }

    @Test
    fun `metrics accumulator preserves raw denominator separates ungrounded samples and evaluates B3 gate`() {
        val acc = CameraShadowMetricsAccumulator()
        val bucket720Near = CameraShadowBucketKey("720p", "near", edgeRegion = false, repetitiveTerrain = false, elevationLevel = 0)
        val bucket720Rep = CameraShadowBucketKey("720p", "far", edgeRegion = true, repetitiveTerrain = true, elevationLevel = 0)
        val bucket1080Mid = CameraShadowBucketKey("1080p", "mid", edgeRegion = false, repetitiveTerrain = false, elevationLevel = 1)

        fun acceptedPred(gx: Int, gz: Int, cx: Double, cz: Double): CameraShadowPrediction.Accepted =
            CameraShadowPrediction.Accepted(
                worldCell = CameraWorldCell(gx, gz),
                canvasCol = defaultGridSpec.cellToCanvasCol(gx),
                canvasRow = defaultGridSpec.cellToCanvasRow(gz),
                continuousWorldCellX = cx,
                continuousWorldCellZ = cz,
                cellCenterMetersX = 0.0,
                cellCenterMetersZ = 0.0,
                coordinateVersion = CAMERA_SHADOW_COORDINATE_VERSION,
                maxVerificationResidualCells = 0.05,
                dltConditionNumber = 12.0,
            )

        // 720p：4 条有真值被接受（其中 1 条错格），1 条有真值被拒识（重复地形），2 条无真值（1 接受 + 1 拒识）
        val xErrs = listOf(0.02, 0.06, 0.10, 0.40)
        val zErrs = listOf(0.01, 0.05, 0.09, 0.20)
        for (i in 0 until 3) {
            acc.record(
                CameraShadowTrialRecord(
                    sampleId = "720_ok_$i",
                    bucket = bucket720Near,
                    prediction = acceptedPred(410 + i, 215, 410.5 + i + xErrs[i], 215.5 + zErrs[i]),
                    groundTruth = CameraShadowGroundTruth.atCellCenter(CameraWorldCell(410 + i, 215), "selected_highlight"),
                ),
            )
        }
        // 第 4 条被接受但格号错（预测 415，真值 414）
        acc.record(
            CameraShadowTrialRecord(
                sampleId = "720_wrong_cell",
                bucket = bucket720Near,
                prediction = acceptedPred(415, 215, 414.5 + xErrs[3], 215.5 + zErrs[3]),
                groundTruth = CameraShadowGroundTruth.atCellCenter(CameraWorldCell(414, 215), "selected_highlight"),
            ),
        )
        // 有真值但被拒识（保留在原始分母）
        acc.record(
            CameraShadowTrialRecord(
                sampleId = "720_rej_truth",
                bucket = bucket720Rep,
                prediction = CameraShadowPrediction.Rejected(
                    CameraShadowRejectionReason.CHUNK_PHASE_ONLY_NO_ABSOLUTE_LANDMARK,
                    "repetitive grass",
                ),
                groundTruth = CameraShadowGroundTruth.atCellCenter(CameraWorldCell(420, 220), "landmark_verified"),
            ),
        )
        // 2 条无独立真值样本（另列计数，不进入接受率与错格率分母）
        acc.record(
            CameraShadowTrialRecord(
                sampleId = "720_no_truth_acc",
                bucket = bucket720Near,
                prediction = acceptedPred(411, 215, 411.5, 215.5),
                groundTruth = null,
            ),
        )
        acc.record(
            CameraShadowTrialRecord(
                sampleId = "720_no_truth_rej",
                bucket = bucket720Rep,
                prediction = CameraShadowPrediction.Rejected(
                    CameraShadowRejectionReason.OUT_OF_ACTIVE_CANVAS,
                    "black bar",
                ),
                groundTruth = null,
            ),
        )

        // 1080p：全被拒识（验证 acceptedWithGroundTruth == 0 时错格率为 null，不可评估）
        acc.record(
            CameraShadowTrialRecord(
                sampleId = "1080_rej_only",
                bucket = bucket1080Mid,
                prediction = CameraShadowPrediction.Rejected(
                    CameraShadowRejectionReason.CALIBRATION_INVALIDATED,
                    "zoom changed",
                ),
                groundTruth = CameraShadowGroundTruth.atCellCenter(CameraWorldCell(416, 216), "selected_highlight"),
            ),
        )

        val report = acc.summarize()
        assertEquals(8, report.overall.totalTrials)
        assertEquals(6, report.overall.trialsWithGroundTruth)
        assertEquals(2, report.overall.trialsWithoutGroundTruth)

        val s720 = report.byResolution.getValue("720p")
        assertEquals(7, s720.totalTrials)
        assertEquals(5, s720.trialsWithGroundTruth)
        assertEquals(2, s720.trialsWithoutGroundTruth)
        assertEquals(4, s720.acceptedWithGroundTruth)
        assertEquals(1, s720.rejectedWithGroundTruth)
        assertEquals(1, s720.acceptedWithoutGroundTruth)
        assertEquals(1, s720.rejectedWithoutGroundTruth)
        assertEquals(0.80, s720.acceptanceRate!!, 1.0e-9)
        assertEquals(1, s720.wrongCellCount)
        assertEquals(0.25, s720.wrongCellRate!!, 1.0e-9)

        // 线性插值验证：xErrs=[0.02, 0.06, 0.10, 0.40] -> p50=0.08, p95=0.10 + 0.85*(0.40-0.10)=0.355
        val axisX = requireNotNull(s720.axisXError)
        assertEquals(0.08, axisX.p50, 1.0e-9)
        assertEquals(0.355, axisX.p95, 1.0e-9)
        assertEquals(0.40, axisX.max, 1.0e-9)
        assertEquals("720_wrong_cell", axisX.worstSampleId)

        // zErrs=[0.01, 0.05, 0.09, 0.20] -> p50=0.07, p95=0.09 + 0.85*(0.20-0.09)=0.1835
        val axisZ = requireNotNull(s720.axisZError)
        assertEquals(0.07, axisZ.p50, 1.0e-9)
        assertEquals(0.1835, axisZ.p95, 1.0e-9)
        assertEquals(0.20, axisZ.max, 1.0e-9)
        assertEquals("720_wrong_cell", axisZ.worstSampleId)

        // 1080p 分母为 0：wrongCellRate 与轴向误差必须为 null（不可评估），绝不写成 0.0
        val s1080 = report.byResolution.getValue("1080p")
        assertEquals(1, s1080.trialsWithGroundTruth)
        assertEquals(0, s1080.acceptedWithGroundTruth)
        assertEquals(0.0, s1080.acceptanceRate!!, 1.0e-9)
        assertNull(s1080.wrongCellRate)
        assertNull(s1080.axisXError)
        assertNull(s1080.axisZError)

        // B3 放行门槛校验：720p 未达标（样本数 < 100、错格 > 0、接受率 < 0.90、X 轴 P95 > 0.25）
        val failGate = CameraShadowLocatorPrep.evaluateB3ResolutionGate("720p", s720)
        assertFalse(failGate.passed)
        assertEquals(4, failGate.failureReasons.size)

        // 构造满足全部 B3 门槛的合成 100 样本批次（验证门槛逻辑可正常放行）
        val passAcc = CameraShadowMetricsAccumulator()
        for (i in 0 until 95) {
            val errX = (i % 10) * 0.015
            val errZ = (i % 8) * 0.018
            passAcc.record(
                CameraShadowTrialRecord(
                    sampleId = "syn_ok_$i",
                    bucket = bucket1080Mid,
                    prediction = acceptedPred(412, 215, 412.5 + errX, 215.5 + errZ),
                    groundTruth = CameraShadowGroundTruth.atCellCenter(CameraWorldCell(412, 215), "synthetic_offline_only"),
                ),
            )
        }
        for (i in 0 until 5) {
            passAcc.record(
                CameraShadowTrialRecord(
                    sampleId = "syn_rej_$i",
                    bucket = bucket1080Mid,
                    prediction = CameraShadowPrediction.Rejected(
                        CameraShadowRejectionReason.CHUNK_PHASE_ONLY_NO_ABSOLUTE_LANDMARK,
                        "synthetic guard",
                    ),
                    groundTruth = CameraShadowGroundTruth.atCellCenter(CameraWorldCell(412, 215), "synthetic_offline_only"),
                ),
            )
        }
        val passSummary = passAcc.summarize().byResolution.getValue("1080p")
        val passGate = CameraShadowLocatorPrep.evaluateB3ResolutionGate("1080p", passSummary)
        assertTrue("Expected B3 gate math to pass synthetic batch: ${passGate.failureReasons}", passGate.passed)
        assertEquals(0.95, passSummary.acceptanceRate!!, 1.0e-9)
        assertEquals(0, passSummary.wrongCellCount)
        assertEquals(0.0, passSummary.wrongCellRate!!, 1.0e-9)
    }
}
