package com.aliothmoon.maafw.blueprint

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import kotlin.math.floor

class BlueprintB0ContractAndDiffTest {

    private val defaultSpec = GridSpec.defaultSample()
    private val defaultTransform = WorldGridTransformV1(defaultSpec)

    private val doc03MinimalBlueprintJson = """
        {
          "schemaVersion": 1,
          "blueprintId": "demo-platform",
          "revision": 1,
          "templateMapKey": "2_10000031",
          "coordinateVersion": "world-cell-v1",
          "metersPerCell": 0.6,
          "scope": [{"gx": 410, "gz": 195, "width": 3, "height": 3}],
          "protected": [{"gx": 413, "gz": 195, "width": 1, "height": 3}],
          "defaultPolicy": "KEEP",
          "targets": [
            {"id": "p1", "kind": "terrain", "gx": 410, "gz": 195, "width": 3, "height": 3,
             "set": {"buildLevel": 2}, "dependsOn": []}
          ]
        }
    """.trimIndent()

    // ========================================================================
    // 1. WorldGridTransformV1（world-cell-v1）坐标契约测试
    // ========================================================================

    @Test
    fun `hand calculated sample 407_227 round trips across world discrete continuous and pixel spaces`() {
        val worldCell = WorldCell(gx = 407, gz = 227)
        val canvasCell = defaultTransform.cellToCanvasOrNull(worldCell)
        assertEquals(CanvasCell(col = 87, row = 44), canvasCell)
        assertEquals(worldCell, defaultTransform.canvasToCellOrNull(canvasCell!!))

        val worldCenter = defaultTransform.cellToWorldCenter(worldCell)
        assertEquals(-5.1, worldCenter.x, 1e-12)
        assertEquals(11.7, worldCenter.z, 1e-12)
        assertEquals(worldCell, defaultTransform.worldToCell(worldCenter))

        val continuous = defaultTransform.worldToCanvasContinuous(worldCenter)
        assertEquals(87.5, continuous.u, 1e-12)
        assertEquals(44.5, continuous.v, 1e-12)
        assertEquals(continuous, defaultTransform.cellToCanvasCenterOrNull(worldCell))

        val backToWorld = defaultTransform.canvasContinuousToWorld(continuous.u, continuous.v)
        assertEquals(-5.1, backToWorld.x, 1e-12)
        assertEquals(11.7, backToWorld.z, 1e-12)

        assertEquals(canvasCell, defaultTransform.worldToCanvasCellOrNull(-5.1, 11.7))
        assertEquals(worldCell, defaultTransform.canvasPointToWorldCellOrNull(87.5, 44.5))

        val (px, py) = defaultTransform.canvasContinuousToPixel(continuous, originPxX = 0.0, originPxY = 0.0, cellSizePx = 16.0)
        assertEquals(1400.0, px, 1e-12)
        assertEquals(712.0, py, 1e-12)
        val backFromPx = defaultTransform.pixelToCanvasContinuous(px, py, originPxX = 0.0, originPxY = 0.0, cellSizePx = 16.0)
        assertEquals(87.5, backFromPx.u, 1e-12)
        assertEquals(44.5, backFromPx.v, 1e-12)
    }

    @Test
    fun `integer boundary plus minus 1e-9 separates horizontal grid line without floor_v drift`() {
        val eps = 1e-9
        // gx=407 左边界 X = (407 - 416) * 0.6 = -5.4；gz=227 下边界 Z = (227 - 208) * 0.6 = 11.4
        val xBoundary = (407 - defaultSpec.originGx) * defaultSpec.metersPerCell
        val zBoundary = (227 - defaultSpec.originGz) * defaultSpec.metersPerCell

        // 水平格线上连续画布坐标 v = 45.0，直接 floor(v) 会误落到 row=45（偏南 1 格）
        val onLineContinuous = defaultTransform.worldToCanvasContinuous(xBoundary, zBoundary)
        assertEquals(87.0, onLineContinuous.u, 1e-12)
        assertEquals(45.0, onLineContinuous.v, 1e-12)
        assertEquals(45, floor(onLineContinuous.v).toInt())

        // 严格先按世界轴 floor 再反转 Z 轴，格线本身归入左闭区间 [407,408) x [227,228) -> (87, 44)
        assertEquals(WorldCell(407, 227), defaultTransform.worldToCell(xBoundary, zBoundary))
        assertEquals(CanvasCell(87, 44), defaultTransform.worldToCanvasCellOrNull(xBoundary, zBoundary))

        // 两侧 ±1e-9 精确分流
        assertEquals(WorldCell(406, 227), defaultTransform.worldToCell(xBoundary - eps, zBoundary + eps))
        assertEquals(CanvasCell(86, 44), defaultTransform.worldToCanvasCellOrNull(xBoundary - eps, zBoundary + eps))

        assertEquals(WorldCell(407, 226), defaultTransform.worldToCell(xBoundary + eps, zBoundary - eps))
        assertEquals(CanvasCell(87, 45), defaultTransform.worldToCanvasCellOrNull(xBoundary + eps, zBoundary - eps))

        assertEquals(WorldCell(407, 227), defaultTransform.worldToCell(xBoundary + eps, zBoundary + eps))
        assertEquals(CanvasCell(87, 44), defaultTransform.worldToCanvasCellOrNull(xBoundary + eps, zBoundary + eps))

        assertEquals(WorldCell(406, 226), defaultTransform.worldToCell(xBoundary - eps, zBoundary - eps))
        assertEquals(CanvasCell(86, 45), defaultTransform.worldToCanvasCellOrNull(xBoundary - eps, zBoundary - eps))
    }

    @Test
    fun `negative world and grid coordinates floor toward negative infinity never toward zero`() {
        val negativeOriginSpec = GridSpec(
            gxMin = -10,
            gzMin = -10,
            width = 20,
            height = 20,
            originGx = 0,
            originGz = 0,
            metersPerCell = 0.6,
        )
        val transform = WorldGridTransformV1(negativeOriginSpec)

        // -0.06 / 0.6 = -0.1，向负无穷取整必为 -1，严禁截断成 0
        assertEquals(WorldCell(-1, -1), transform.worldToCell(-0.06, -0.0001))
        assertEquals(CanvasCell(9, 10), transform.worldToCanvasCellOrNull(-0.06, -0.0001))

        // -0.6 恰好在 gx=-1 的下边界；-0.6 - 1e-9 必落入 gx=-2
        assertEquals(WorldCell(-1, -1), transform.worldToCell(-0.6, -0.6))
        assertEquals(WorldCell(-2, -2), transform.worldToCell(-0.6 - 1e-9, -0.6 - 1e-9))
        assertEquals(WorldCell(-1, -1), transform.worldToCell(-0.6 + 1e-9, -0.6 + 1e-9))

        // 默认样本下极大负世界坐标亦向负无穷 floor（(-250.0/0.6) + 416 = -0.6666... -> -1）
        val farNeg = defaultTransform.worldToCell(-250.0, -125.0)
        assertEquals(WorldCell(-1, -1), farNeg)
        // 越界默认画布必须拒识，不吸附到 (0, H-1)
        assertNull(defaultTransform.worldToCanvasCellOrNull(-250.0, -125.0))
    }

    @Test
    fun `four corners map accurately and out of bounds points are rejected without edge clamping`() {
        // 四角精确映射
        val sw = WorldCell(320, 128)
        val se = WorldCell(527, 128)
        val nw = WorldCell(320, 271)
        val ne = WorldCell(527, 271)

        assertEquals(CanvasCell(0, 143), defaultTransform.cellToCanvasOrNull(sw))
        assertEquals(CanvasCell(207, 143), defaultTransform.cellToCanvasOrNull(se))
        assertEquals(CanvasCell(0, 0), defaultTransform.cellToCanvasOrNull(nw))
        assertEquals(CanvasCell(207, 0), defaultTransform.cellToCanvasOrNull(ne))

        assertEquals(sw, defaultTransform.canvasToCellOrNull(CanvasCell(0, 143)))
        assertEquals(se, defaultTransform.canvasToCellOrNull(CanvasCell(207, 143)))
        assertEquals(nw, defaultTransform.canvasToCellOrNull(CanvasCell(0, 0)))
        assertEquals(ne, defaultTransform.canvasToCellOrNull(CanvasCell(207, 0)))

        // 离散格越界直接拒识
        assertNull(defaultTransform.cellToCanvasOrNull(WorldCell(319, 128)))
        assertNull(defaultTransform.cellToCanvasOrNull(WorldCell(528, 128)))
        assertNull(defaultTransform.cellToCanvasOrNull(WorldCell(320, 127)))
        assertNull(defaultTransform.cellToCanvasOrNull(WorldCell(320, 272)))
        assertNull(defaultTransform.canvasToCellOrNull(CanvasCell(-1, 0)))
        assertNull(defaultTransform.canvasToCellOrNull(CanvasCell(208, 0)))
        assertNull(defaultTransform.canvasToCellOrNull(CanvasCell(0, -1)))
        assertNull(defaultTransform.canvasToCellOrNull(CanvasCell(0, 144)))

        // 画布连续触点越界拒识（左闭右开 [0, W) x [0, H)），绝不吸附到合法边缘
        assertEquals(nw, defaultTransform.canvasPointToWorldCellOrNull(0.0, 0.0))
        assertEquals(se, defaultTransform.canvasPointToWorldCellOrNull(208.0 - 1e-9, 144.0 - 1e-9))
        assertNull(defaultTransform.canvasPointToWorldCellOrNull(-1e-9, 0.5))
        assertNull(defaultTransform.canvasPointToWorldCellOrNull(208.0, 0.5))
        assertNull(defaultTransform.canvasPointToWorldCellOrNull(0.5, -1e-9))
        assertNull(defaultTransform.canvasPointToWorldCellOrNull(0.5, 144.0))
        assertNull(defaultTransform.canvasPointToWorldCellOrNull(Double.NaN, 1.0))
        assertNull(defaultTransform.canvasPointToWorldCellOrNull(1.0, Double.POSITIVE_INFINITY))
    }

    @Test
    fun `grid expansion changes canvas indices but keeps world cell strictly invariant`() {
        val expandedSpec = GridSpec(
            gxMin = 288,
            gzMin = 96,
            width = 272,
            height = 208,
            originGx = defaultSpec.originGx,
            originGz = defaultSpec.originGz,
            metersPerCell = defaultSpec.metersPerCell,
        )
        val expandedTransform = WorldGridTransformV1(expandedSpec)

        val probeWorldPoints = listOf(
            WorldPoint(-5.1, 11.7),
            WorldPoint(0.0, 0.0),
            WorldPoint(-57.6, -48.0),
            WorldPoint(66.9, 38.1),
        )
        for (pt in probeWorldPoints) {
            val cellBefore = defaultTransform.worldToCell(pt)
            val cellAfter = expandedTransform.worldToCell(pt)
            assertEquals("扩图后世界格必须绝对不变: $pt", cellBefore, cellAfter)

            val centerBefore = defaultTransform.cellToWorldCenter(cellBefore)
            val centerAfter = expandedTransform.cellToWorldCenter(cellAfter)
            assertEquals(centerBefore.x, centerAfter.x, 1e-12)
            assertEquals(centerBefore.z, centerAfter.z, 1e-12)

            val canvasBefore = defaultTransform.cellToCanvasOrNull(cellBefore)!!
            val canvasAfter = expandedTransform.cellToCanvasOrNull(cellAfter)!!
            assertNotEquals("扩图偏移后画布索引应随新边界重算", canvasBefore, canvasAfter)
            assertEquals(cellBefore, expandedTransform.canvasToCellOrNull(canvasAfter))
        }
    }

    // ========================================================================
    // 2. 蓝图协议 JSON 往返、导入校验与同模板显式岛屿绑定测试
    // ========================================================================

    @Test
    fun `doc 03 minimal target json round trips and keeps omitted water policy as KEEP`() {
        val imported = BlueprintJsonCodec.importAndValidate(doc03MinimalBlueprintJson, defaultSpec)
        assertTrue(imported.isSuccess)
        val doc = imported.document!!

        assertEquals(1, doc.schemaVersion)
        assertEquals("demo-platform", doc.blueprintId)
        assertEquals(1, doc.revision)
        assertEquals("2_10000031", doc.templateMapKey)
        assertEquals("world-cell-v1", doc.coordinateVersion)
        assertEquals(0.6, doc.metersPerCell, 1e-12)
        assertEquals("KEEP", doc.defaultPolicy)
        assertEquals(listOf(GridRect(410, 195, 3, 3)), doc.scope)
        assertEquals(listOf(GridRect(413, 195, 1, 3)), doc.protectedZones)

        val p1 = doc.targets.single()
        assertEquals("p1", p1.id)
        assertEquals("terrain", p1.kind)
        assertEquals(2, p1.set.buildLevel)
        // 未声明水体属性必须保持 null / KEEP，严禁解释为填平（false）
        assertNull(p1.set.waterPresent)
        assertEquals("KEEP", p1.set.waterPolicyDescription())

        // 左闭右开矩形锚点：gx=410..412, gz=195..197 共 9 格
        val cells = p1.footprintCells()
        assertEquals(9, cells.size)
        assertTrue(WorldCell(410, 195) in cells)
        assertTrue(WorldCell(412, 197) in cells)
        assertFalse(WorldCell(413, 195) in cells)
        assertFalse(WorldCell(410, 198) in cells)

        // JSON 编码再解码严格往返，且不写出 waterPresent=false
        val encoded = BlueprintJsonCodec.encodeBlueprint(doc, pretty = false)
        assertFalse(encoded.contains("waterPresent"))
        val redecoded = BlueprintJsonCodec.decodeBlueprint(encoded)
        assertTrue(redecoded is BlueprintDecodeResult.Success)
        assertEquals(doc, (redecoded as BlueprintDecodeResult.Success).document)
    }

    @Test
    fun `blueprint import rejects invalid schema dimensions bounds protected overlap and cycles`() {
        val base = (BlueprintJsonCodec.decodeBlueprint(doc03MinimalBlueprintJson) as BlueprintDecodeResult.Success).document

        // 未知版本 + 未知坐标版本 + 非 KEEP 策略
        val badHeader = base.copy(schemaVersion = 99, coordinateVersion = "legacy-v0", defaultPolicy = "CLEAR")
        val headerRes = BlueprintValidator.validate(badHeader, defaultSpec)
        assertFalse(headerRes.valid)
        val headerCodes = headerRes.issues.map { it.code }.toSet()
        assertTrue(BlueprintValidationErrorCode.UNSUPPORTED_SCHEMA_VERSION in headerCodes)
        assertTrue(BlueprintValidationErrorCode.UNSUPPORTED_COORDINATE_VERSION in headerCodes)
        assertTrue(BlueprintValidationErrorCode.INVALID_DEFAULT_POLICY in headerCodes)

        // 非法尺寸（0 或负数）
        val badSize = base.copy(
            targets = listOf(base.targets.single().copy(width = 0, height = -2)),
        )
        val sizeRes = BlueprintValidator.validate(badSize, defaultSpec)
        assertFalse(sizeRes.valid)
        assertTrue(sizeRes.issues.any { it.code == BlueprintValidationErrorCode.INVALID_RECT_DIMENSIONS })

        // 坐标越界（超出 GridSpec）
        val outOfBounds = base.copy(
            scope = listOf(GridRect(526, 195, 3, 3)),
            targets = listOf(base.targets.single().copy(gx = 526, gz = 195)),
        )
        val oobRes = BlueprintValidator.validate(outOfBounds, defaultSpec)
        assertFalse(oobRes.valid)
        assertTrue(oobRes.issues.any { it.code == BlueprintValidationErrorCode.COORDINATE_OUT_OF_BOUNDS })

        // 保护区重叠冲突
        val protectedOverlap = base.copy(
            scope = listOf(GridRect(410, 195, 5, 3)),
            targets = listOf(base.targets.single().copy(width = 4)), // 覆盖 gx=413 与 protected 重叠
        )
        val protRes = BlueprintValidator.validate(protectedOverlap, defaultSpec)
        assertFalse(protRes.valid)
        assertTrue(protRes.issues.any { it.code == BlueprintValidationErrorCode.PROTECTED_ZONE_CONFLICT })

        // 3 节点依赖环检测（a -> b -> c -> a）
        val cyclic = base.copy(
            scope = listOf(GridRect(410, 195, 3, 3)),
            targets = listOf(
                BlueprintTarget("a", "terrain", 410, 195, 1, 1, BlueprintTargetSet(buildLevel = 2), listOf("c")),
                BlueprintTarget("b", "terrain", 411, 195, 1, 1, BlueprintTargetSet(buildLevel = 2), listOf("a")),
                BlueprintTarget("c", "terrain", 412, 195, 1, 1, BlueprintTargetSet(buildLevel = 2), listOf("b")),
            ),
        )
        val cycleRes = BlueprintValidator.validate(cyclic, defaultSpec)
        assertFalse(cycleRes.valid)
        assertTrue(cycleRes.issues.any { it.code == BlueprintValidationErrorCode.DEPENDENCY_CYCLE })
        assertTrue(cycleRes.topologicalOrder.isEmpty())

        // 合法 DAG 应返回确定性拓扑序
        val validDag = cyclic.copy(
            targets = listOf(
                BlueprintTarget("c", "terrain", 412, 195, 1, 1, BlueprintTargetSet(buildLevel = 2), listOf("b")),
                BlueprintTarget("b", "terrain", 411, 195, 1, 1, BlueprintTargetSet(buildLevel = 2), listOf("a")),
                BlueprintTarget("a", "terrain", 410, 195, 1, 1, BlueprintTargetSet(buildLevel = 2), emptyList()),
            ),
        )
        val dagRes = BlueprintValidator.validate(validDag, defaultSpec)
        assertTrue(dagRes.valid)
        assertEquals(listOf("a", "b", "c"), dagRes.topologicalOrder)
    }

    @Test
    fun `json codec rejects local execution fields embedded inside shareable blueprint`() {
        val pollutedJson = """
            {
              "schemaVersion": 1,
              "blueprintId": "demo-platform",
              "revision": 1,
              "templateMapKey": "2_10000031",
              "coordinateVersion": "world-cell-v1",
              "metersPerCell": 0.6,
              "islandInstanceId": "island-A",
              "executionJournal": [],
              "scope": [{"gx": 410, "gz": 195, "width": 3, "height": 3}],
              "targets": []
            }
        """.trimIndent()
        val res = BlueprintJsonCodec.decodeBlueprint(pollutedJson)
        assertTrue(res is BlueprintDecodeResult.Failure)
        assertEquals(
            BlueprintCodecErrorCode.FORBIDDEN_LOCAL_EXECUTION_FIELD,
            (res as BlueprintDecodeResult.Failure).code,
        )

        val missingFieldJson = """{"schemaVersion": 1, "blueprintId": "only-id"}"""
        val missingRes = BlueprintJsonCodec.decodeBlueprint(missingFieldJson)
        assertTrue(missingRes is BlueprintDecodeResult.Failure)
        assertEquals(
            BlueprintCodecErrorCode.MISSING_REQUIRED_FIELD,
            (missingRes as BlueprintDecodeResult.Failure).code,
        )
    }

    // ========================================================================
    // 3. 强制 3×3 平台示例与三方差分引擎核心断言
    // ========================================================================

    @Test
    fun `mandatory 3x3 platform example reports 7 of 9 satisfied 1 pending 1 unknown and 2 conflicts without erasing verified cells`() {
        val blueprint = (BlueprintJsonCodec.decodeBlueprint(doc03MinimalBlueprintJson) as BlueprintDecodeResult.Success).document
        val binding = IslandBlueprintBinding(
            accountKey = "acct_anon_01",
            islandInstanceId = "island_main_A",
            templateMapKey = "2_10000031",
            blueprintId = "demo-platform",
            revision = 1,
            boundAtMs = 1_000L,
        )

        val p1Cells = blueprint.targets.single().footprintCells() // 9 格：gx=410..412, gz=195..197
        val alreadyPresentCells = p1Cells.subList(0, 3).toSet() // 3 格基线已满足
        val newlyVerifiedCells = p1Cells.subList(3, 7).toSet()  // 4 格本轮施工后核实
        val pendingCell = p1Cells[7]                            // 1 格待做（差一层）
        val unknownCell = p1Cells[8]                            // 1 格未知（缺有效高程）
        val protectedConflictCell = WorldCell(413, 195)         // 保护区内 1 格意外变化
        val outOfScopeConflictCell = WorldCell(409, 195)        // 作用区外 1 格意外变化

        val s0Cells = LinkedHashMap<WorldCell, TerrainCellObservation>()
        val s1Cells = LinkedHashMap<WorldCell, TerrainCellObservation>()

        for (cell in p1Cells) {
            val baseLevel = if (cell in alreadyPresentCells) 2 else 1
            s0Cells[cell] = presentTerrain(cell, buildLevel = baseLevel, waterPresent = true)
            s1Cells[cell] = when (cell) {
                in alreadyPresentCells -> presentTerrain(cell, buildLevel = 2, waterPresent = true)
                in newlyVerifiedCells -> presentTerrain(cell, buildLevel = 2, waterPresent = true)
                pendingCell -> presentTerrain(cell, buildLevel = 1, waterPresent = true)
                unknownCell -> TerrainCellObservation(
                    cell = cell,
                    availability = LayerAvailability.MISSING,
                    buildLevel = null,
                    sourceEvidenceId = "missing_height_tile",
                )
                else -> error("unexpected")
            }
        }

        // 构造 2 格计划外变化：1 格位于保护区，1 格位于作用区外
        s0Cells[protectedConflictCell] = presentTerrain(protectedConflictCell, buildLevel = 1)
        s1Cells[protectedConflictCell] = presentTerrain(protectedConflictCell, buildLevel = 2)
        s0Cells[outOfScopeConflictCell] = presentTerrain(outOfScopeConflictCell, buildLevel = 1)
        s1Cells[outOfScopeConflictCell] = presentTerrain(outOfScopeConflictCell, buildLevel = 2)

        val s0 = makeSnapshot("snap_s0", "acct_anon_01", "island_main_A", 2_000L, s0Cells)
        val s1 = makeSnapshot("snap_s1", "acct_anon_01", "island_main_A", 3_000L, s1Cells)

        val report = ObservationDiffEngine.evaluate(
            blueprint = blueprint,
            binding = binding,
            baseline = s0,
            current = s1,
        )

        // 核心双口径计数：分母严格保留 UNKNOWN（9），目标满足率 = 7/9，区分已有 3 与本轮新建 4
        assertEquals(9, report.terrainProgress.totalTargets)
        assertEquals(3, report.terrainProgress.alreadyPresentCount)
        assertEquals(4, report.terrainProgress.verifiedCount)
        assertEquals(4, report.terrainProgress.verifiedInCurrentRoundCount)
        assertEquals(7, report.terrainProgress.satisfiedCount)
        assertEquals(7.0 / 9.0, report.terrainProgress.satisfactionRate, 1e-12)
        assertEquals(1, report.terrainProgress.pendingCount)
        assertEquals(1, report.terrainProgress.unknownCount)

        // 2 格冲突优先阻断暂停，且暂停原因清晰
        assertEquals(2, report.conflicts.size)
        assertTrue(report.conflicts.any { it.kind == ConflictKind.PROTECTED_ZONE_MODIFIED && it.cell == protectedConflictCell })
        assertTrue(report.conflicts.any { it.kind == ConflictKind.OUT_OF_SCOPE_MODIFIED && it.cell == outOfScopeConflictCell })
        assertTrue(report.executionPaused)
        assertFalse(report.canProceedExecution)
        assertTrue(report.pauseReasons.any { it.contains("conflict") && it.contains("protected_zone_modified") && it.contains("out_of_scope_modified") })

        // 冲突绝不抹去已核实的 7 格分项结果
        val preservedAlready = report.terrainCellDiffs.filter { it.state == TargetProgressState.ALREADY_PRESENT }.map { it.cell }.toSet()
        val preservedVerified = report.terrainCellDiffs.filter { it.state == TargetProgressState.VERIFIED }.map { it.cell }.toSet()
        assertEquals(alreadyPresentCells, preservedAlready)
        assertEquals(newlyVerifiedCells, preservedVerified)
        assertEquals(TargetProgressState.UNKNOWN, report.terrainCellDiffs.single { it.cell == unknownCell }.state)
        assertTrue("暂停时严禁下发待执行格", report.actionablePendingCells.isEmpty())

        // 对照验证：消除 2 格意外变化后，仅 1 格 PENDING 可执行，UNKNOWN 格绝不触发补做
        val s1NoConflictCells = LinkedHashMap(s1Cells).apply {
            this[protectedConflictCell] = presentTerrain(protectedConflictCell, buildLevel = 1)
            this[outOfScopeConflictCell] = presentTerrain(outOfScopeConflictCell, buildLevel = 1)
        }
        val reportNoConflict = ObservationDiffEngine.evaluate(
            blueprint = blueprint,
            binding = binding,
            baseline = s0,
            current = makeSnapshot("snap_s1_clean", "acct_anon_01", "island_main_A", 3_100L, s1NoConflictCells),
        )
        assertFalse(reportNoConflict.executionPaused)
        assertEquals(listOf(pendingCell), reportNoConflict.actionablePendingCells)
        assertFalse("UNKNOWN 格严禁生成补做指令", unknownCell in reportNoConflict.actionablePendingCells)
    }

    @Test
    fun `interpolated height and missing layer never count as satisfied or known empty`() {
        val blueprint = (BlueprintJsonCodec.decodeBlueprint(doc03MinimalBlueprintJson) as BlueprintDecodeResult.Success).document
        val binding = IslandBlueprintBinding("acct_anon_01", "island_main_A", "2_10000031", "demo-platform", 1, 1_000L)
        val p1Cells = blueprint.targets.single().footprintCells()

        val s0Cells = p1Cells.associateWith { presentTerrain(it, buildLevel = 1) }
        val s1Cells = LinkedHashMap<WorldCell, TerrainCellObservation>()
        p1Cells.forEachIndexed { idx, cell ->
            s1Cells[cell] = if (idx < 8) {
                presentTerrain(cell, buildLevel = 2)
            } else {
                // 刻意给 INTERPOLATED 格填上目标高度 2，验证绝不把插值当成已核实
                TerrainCellObservation(
                    cell = cell,
                    availability = LayerAvailability.INTERPOLATED,
                    buildLevel = 2,
                    sourceEvidenceId = "nav_hole_fill_interp",
                )
            }
        }

        val interpReport = ObservationDiffEngine.evaluate(
            blueprint = blueprint,
            binding = binding,
            baseline = makeSnapshot("s0", "acct_anon_01", "island_main_A", 1_000L, s0Cells),
            current = makeSnapshot("s1", "acct_anon_01", "island_main_A", 2_000L, s1Cells),
        )
        assertEquals(9, interpReport.terrainProgress.totalTargets)
        assertEquals(8, interpReport.terrainProgress.verifiedCount)
        assertEquals(1, interpReport.terrainProgress.unknownCount)
        assertTrue(DiffFailureCategory.INTERPOLATED_OR_UNVERIFIED_DATA in interpReport.failureCategories)
        assertTrue("插值格不得生成补做指令", interpReport.actionablePendingCells.isEmpty())

        // 整层 TERRAIN_HEIGHT 缺失时，全部 9 格必须为 UNKNOWN（绝不判 KNOWN_EMPTY 或满足）
        val missingLayerSnapshot = makeSnapshot(
            snapshotId = "s1_missing_layer",
            accountKey = "acct_anon_01",
            islandInstanceId = "island_main_A",
            capturedAtMs = 2_500L,
            terrainCells = s1Cells,
            layers = mapOf(
                BlueprintLayerKind.TERRAIN_HEIGHT to LayerEvidence(
                    kind = BlueprintLayerKind.TERRAIN_HEIGHT,
                    availability = LayerAvailability.MISSING,
                    detail = "open_area_height_missing",
                ),
            ),
        )
        val missingLayerReport = ObservationDiffEngine.evaluate(
            blueprint = blueprint,
            binding = binding,
            baseline = makeSnapshot("s0", "acct_anon_01", "island_main_A", 1_000L, s0Cells),
            current = missingLayerSnapshot,
        )
        assertEquals(9, missingLayerReport.terrainProgress.unknownCount)
        assertEquals(0, missingLayerReport.terrainProgress.satisfiedCount)
        assertTrue(DiffFailureCategory.MISSING_REQUIRED_LAYER in missingLayerReport.failureCategories)
        assertTrue(missingLayerReport.actionablePendingCells.isEmpty())
    }

    @Test
    fun `all eight progress states baseline regression conflict and mixed terrain object counting`() {
        val blueprint = BlueprintDocument(
            schemaVersion = 1,
            blueprintId = "mixed-plan",
            revision = 1,
            templateMapKey = "2_10000031",
            coordinateVersion = "world-cell-v1",
            metersPerCell = 0.6,
            scope = listOf(GridRect(410, 195, 8, 4)),
            protectedZones = emptyList(),
            defaultPolicy = "KEEP",
            targets = listOf(
                BlueprintTarget("t_already", "terrain", 410, 195, 1, 1, BlueprintTargetSet(buildLevel = 2)),
                BlueprintTarget("t_verified", "terrain", 411, 195, 1, 1, BlueprintTargetSet(buildLevel = 2)),
                // 重叠同一格 (411, 195) 且属性兼容：验证按格去重，不重复计入地形分母
                BlueprintTarget("t_verified_dup", "terrain", 411, 195, 1, 1, BlueprintTargetSet(buildLevel = 2)),
                BlueprintTarget("t_pending", "terrain", 412, 195, 1, 1, BlueprintTargetSet(buildLevel = 2)),
                BlueprintTarget("t_unknown", "terrain", 413, 195, 1, 1, BlueprintTargetSet(buildLevel = 2)),
                BlueprintTarget("t_wait", "terrain", 414, 195, 1, 1, BlueprintTargetSet(buildLevel = 2)),
                BlueprintTarget("t_blocked", "terrain", 415, 195, 1, 1, BlueprintTargetSet(buildLevel = 2)),
                BlueprintTarget("t_regressed", "terrain", 416, 195, 1, 1, BlueprintTargetSet(buildLevel = 2)),
                // 2×2 物件：按实例计数为 1 件（即使占地 4 格）
                BlueprintTarget("obj_verified", "object", 410, 197, 2, 2, BlueprintTargetSet(catalogId = "bench_wood", rotationDeg = 90)),
                BlueprintTarget("obj_misplaced", "object", 412, 197, 1, 1, BlueprintTargetSet(catalogId = "lamp_post")),
                BlueprintTarget("obj_model_pending", "object", 414, 197, 1, 1, BlueprintTargetSet(catalogId = "statue_cat")),
                BlueprintTarget("obj_dep_on_pending", "object", 415, 197, 1, 1, BlueprintTargetSet(catalogId = "pot_small"), dependsOn = listOf("t_pending")),
            ),
        )
        val binding = IslandBlueprintBinding("acct_01", "island_A", "2_10000031", "mixed-plan", 1, 100L)

        val s0Terrain = mapOf(
            WorldCell(410, 195) to presentTerrain(WorldCell(410, 195), 2),
            WorldCell(411, 195) to presentTerrain(WorldCell(411, 195), 1),
            WorldCell(412, 195) to presentTerrain(WorldCell(412, 195), 1),
            WorldCell(413, 195) to presentTerrain(WorldCell(413, 195), 1),
            WorldCell(414, 195) to presentTerrain(WorldCell(414, 195), 1),
            WorldCell(415, 195) to presentTerrain(WorldCell(415, 195), 1),
            WorldCell(416, 195) to presentTerrain(WorldCell(416, 195), 2), // 基线原本满足
        )
        val s1Terrain = mapOf(
            WorldCell(410, 195) to presentTerrain(WorldCell(410, 195), 2),
            WorldCell(411, 195) to presentTerrain(WorldCell(411, 195), 2),
            WorldCell(412, 195) to presentTerrain(WorldCell(412, 195), 1),
            WorldCell(413, 195) to TerrainCellObservation(WorldCell(413, 195), LayerAvailability.UNVERIFIED, buildLevel = 2),
            WorldCell(414, 195) to presentTerrain(WorldCell(414, 195), 1),
            WorldCell(415, 195) to presentTerrain(WorldCell(415, 195), 1, operable = false, blockedReason = "石头阻挡"),
            WorldCell(416, 195) to presentTerrain(WorldCell(416, 195), 1), // 基线已满足格被破坏 -> CONFLICT
        )
        val s1Objects = listOf(
            ObservedObjectInstance(
                instanceId = "inst_bench",
                catalogId = "bench_wood",
                anchor = WorldCell(410, 197),
                footprint = setOf(WorldCell(410, 197), WorldCell(411, 197), WorldCell(410, 198), WorldCell(411, 198)),
                rotationDeg = 90,
            ),
            // 偏位 +1 格放置
            ObservedObjectInstance(
                instanceId = "inst_lamp_shifted",
                catalogId = "lamp_post",
                anchor = WorldCell(413, 197),
                footprint = setOf(WorldCell(413, 197)),
            ),
            // 占地正确但型号缺失 -> “位置已确认，型号待核实”（UNKNOWN）
            ObservedObjectInstance(
                instanceId = "inst_statue_unknown_model",
                catalogId = null,
                anchor = WorldCell(414, 197),
                footprint = setOf(WorldCell(414, 197)),
            ),
        )

        val journal = ExecutionJournal()
        val waitKey = ExecutionOperationKey("island_A", "mixed-plan", 1, "t_wait", 0)
        val intent = journal.recordIntent(waitKey, 1_500L, "s0").getOrThrow()
        journal.markSubmitted(waitKey, intent.attemptNumber).getOrThrow()

        val report = ObservationDiffEngine.evaluate(
            blueprint = blueprint,
            binding = binding,
            baseline = makeSnapshot("s0", "acct_01", "island_A", 1_000L, s0Terrain),
            current = makeSnapshot("s1", "acct_01", "island_A", 2_000L, s1Terrain, objects = s1Objects),
            journal = journal,
        )

        // 地形按目标格去重：8 个地形目标实际只占 7 个唯一格
        assertEquals(7, report.terrainProgress.totalTargets)
        assertEquals(1, report.terrainProgress.alreadyPresentCount)
        assertEquals(1, report.terrainProgress.verifiedCount)
        assertEquals(1, report.terrainProgress.pendingCount)
        assertEquals(1, report.terrainProgress.unknownCount)
        assertEquals(1, report.terrainProgress.waitingSyncCount)
        assertEquals(1, report.terrainProgress.blockedCount)
        assertEquals(1, report.terrainProgress.conflictCount)

        // 物件按实例计数：4 个物件目标计为 4（2×2 物件只计 1 件）
        assertEquals(4, report.objectProgress.totalTargets)
        assertEquals(1, report.objectProgress.verifiedCount)
        assertEquals(1, report.objectProgress.misplacedCount)
        assertEquals(1, report.objectProgress.unknownCount)
        assertEquals(1, report.objectProgress.pendingCount)

        // 8 态全部出现且精确归类
        val allStates = (report.terrainCellDiffs.map { it.state } + report.objectTargetDiffs.map { it.state }).toSet()
        assertEquals(TargetProgressState.entries.toSet(), allStates)

        val misplaced = report.objectTargetDiffs.single { it.targetId == "obj_misplaced" }
        assertEquals(1, misplaced.misplacedDeltaGx)
        assertEquals(0, misplaced.misplacedDeltaGz)

        val modelPending = report.objectTargetDiffs.single { it.targetId == "obj_model_pending" }
        assertTrue(modelPending.footprintConfirmed)
        assertTrue(modelPending.modelPendingVerification)
        assertEquals(TargetProgressState.UNKNOWN, modelPending.state)

        // 基线破坏触发 CONFLICT 并暂停，但不抹去已核实项
        assertTrue(report.conflicts.any { it.kind == ConflictKind.BASELINE_SATISFIED_BROKEN && it.cell == WorldCell(416, 195) })
        assertTrue(report.executionPaused)
        assertEquals(2, report.terrainProgress.satisfiedCount)
        assertEquals(1, report.objectProgress.satisfiedCount)

        // 验证无冲突无未结 journal 时，前置未满足的依赖目标不得进入可执行清单
        val cleanS1Terrain = LinkedHashMap(s1Terrain).apply {
            this[WorldCell(416, 195)] = presentTerrain(WorldCell(416, 195), 2)
        }
        val cleanReport = ObservationDiffEngine.evaluate(
            blueprint = blueprint,
            binding = binding,
            baseline = makeSnapshot("s0", "acct_01", "island_A", 1_000L, s0Terrain),
            current = makeSnapshot("s1_clean", "acct_01", "island_A", 2_000L, cleanS1Terrain, objects = s1Objects),
            journal = null,
        )
        assertFalse(cleanReport.executionPaused)
        assertTrue("t_pending" in cleanReport.actionablePendingTargetIds)
        assertFalse("前置 t_pending 未满足前，obj_dep_on_pending 不得派发", "obj_dep_on_pending" in cleanReport.actionablePendingTargetIds)
    }

    // ========================================================================
    // 4. 同模板两岛隔离、旧版本/导航切版与异步读错配测试
    // ========================================================================

    @Test
    fun `same template two islands cannot silently cross apply and async or nav mismatches pause execution`() {
        val blueprint = (BlueprintJsonCodec.decodeBlueprint(doc03MinimalBlueprintJson) as BlueprintDecodeResult.Success).document
        val cells = blueprint.targets.single().footprintCells().associateWith { presentTerrain(it, 2) }

        val bindingIslandA = IslandBlueprintBinding("acct_01", "island_A", "2_10000031", "demo-platform", 1, 100L)
        val snapIslandAS0 = makeSnapshot("a_s0", "acct_01", "island_A", 1_000L, cells, navVersionId = "979558961")
        val snapIslandBS1 = makeSnapshot("b_s1", "acct_01", "island_B", 2_000L, cells, navVersionId = "979558961")

        // 同模板两岛（均为 2_10000031）跨岛套用 -> 硬拒绝
        val crossIsland = ObservationDiffEngine.evaluate(
            blueprint = blueprint,
            binding = bindingIslandA,
            baseline = snapIslandBS1.copy(snapshotId = "b_s0", capturedAtMs = 1_000L),
            current = snapIslandBS1,
        )
        assertTrue(crossIsland.executionPaused)
        assertTrue(DiffFailureCategory.ISLAND_OR_ACCOUNT_MISMATCH in crossIsland.failureCategories)
        assertEquals(0, crossIsland.terrainProgress.satisfiedCount)
        assertEquals(9, crossIsland.terrainProgress.unknownCount)

        // 未绑定当前岛 -> 拒识 UNBOUND_ISLAND
        val unbound = ObservationDiffEngine.evaluate(
            blueprint = blueprint,
            binding = null,
            baseline = snapIslandAS0,
            current = snapIslandAS0.copy(snapshotId = "a_s1", capturedAtMs = 2_000L),
        )
        assertTrue(unbound.executionPaused)
        assertTrue(DiffFailureCategory.UNBOUND_ISLAND in unbound.failureCategories)

        // 旧 NAV 混入（979558961 -> 1810006576）-> NAV_VERSION_MISMATCH
        val navMismatch = ObservationDiffEngine.evaluate(
            blueprint = blueprint,
            binding = bindingIslandA,
            baseline = snapIslandAS0,
            current = snapIslandAS0.copy(snapshotId = "a_s1_oldnav", capturedAtMs = 2_000L, navVersionId = "1810006576"),
        )
        assertTrue(navMismatch.executionPaused)
        assertTrue(DiffFailureCategory.NAV_VERSION_MISMATCH in navMismatch.failureCategories)

        // 异步读取不一致（前后目录枚举/同大小覆盖失败）-> SNAPSHOT_INCONSISTENT_ASYNC_READ
        val asyncMismatch = ObservationDiffEngine.evaluate(
            blueprint = blueprint,
            binding = bindingIslandA,
            baseline = snapIslandAS0,
            current = snapIslandAS0.copy(
                snapshotId = "a_s1_torn",
                capturedAtMs = 2_000L,
                manifestConsistent = false,
                consistencyFailureReason = "同大小覆盖 SHA-256 变更",
            ),
        )
        assertTrue(asyncMismatch.executionPaused)
        assertTrue(DiffFailureCategory.SNAPSHOT_INCONSISTENT_ASYNC_READ in asyncMismatch.failureCategories)

        // 快照时间戳倒流（旧快照覆盖）-> SNAPSHOT_STALE_OR_REVERSED
        val reversedSnap = ObservationDiffEngine.evaluate(
            blueprint = blueprint,
            binding = bindingIslandA,
            baseline = snapIslandAS0.copy(capturedAtMs = 5_000L),
            current = snapIslandAS0.copy(snapshotId = "a_s1_older", capturedAtMs = 4_000L),
        )
        assertTrue(reversedSnap.executionPaused)
        assertTrue(DiffFailureCategory.SNAPSHOT_STALE_OR_REVERSED in reversedSnap.failureCategories)
    }

    // ========================================================================
    // 5. ExecutionJournal 本机防重日志测试
    // ========================================================================

    @Test
    fun `execution journal enforces 5-tuple idempotency and denies retries on WAITING_SYNC or UNKNOWN`() {
        val journal = ExecutionJournal()
        val keyStep0 = ExecutionOperationKey(
            islandInstanceId = "island_A",
            blueprintId = "demo-platform",
            revision = 1,
            targetId = "p1",
            step = 0,
        )
        val keyStep1 = keyStep0.copy(step = 1)
        val keyOtherIsland = keyStep0.copy(islandInstanceId = "island_B")

        assertNotEquals(keyStep0.canonicalKey(), keyStep1.canonicalKey())
        assertNotEquals(keyStep0.canonicalKey(), keyOtherIsland.canonicalKey())

        // 1) 首次意图持久化 -> 放行并记录 attemptNumber = 1
        val entry1 = journal.recordIntent(keyStep0, requestedAtMs = 10_000L, baselineSnapshotId = "snap_0").getOrThrow()
        assertEquals(1, entry1.attemptNumber)
        assertEquals(JournalSubmissionStatus.INTENT_RECORDED, entry1.submissionStatus)

        // 在途意图未落定前禁止重复提交
        val inFlightDeny = journal.canSubmit(keyStep0)
        assertTrue(inFlightDeny is JournalSubmissionDecision.Denied)
        assertEquals(JournalDenyReason.INTENT_IN_FLIGHT, (inFlightDeny as JournalSubmissionDecision.Denied).reasonCode)

        // 2) 标记已提交进入 WAITING_SYNC -> 严禁重复提交同一键及同岛下一步，并要求先刷新快照对账
        journal.markSubmitted(keyStep0, attemptNumber = 1).getOrThrow()
        val waitingDeny = journal.canSubmit(keyStep0)
        assertTrue(waitingDeny is JournalSubmissionDecision.Denied)
        waitingDeny as JournalSubmissionDecision.Denied
        assertEquals(JournalDenyReason.ALREADY_WAITING_SYNC, waitingDeny.reasonCode)
        assertTrue(waitingDeny.requiresSnapshotReconciliation)
        assertTrue(journal.recordIntent(keyStep0, 11_000L, "snap_0").isFailure)

        val nextStepDeny = journal.canSubmit(keyStep1)
        assertTrue(nextStepDeny is JournalSubmissionDecision.Denied)
        assertEquals(
            JournalDenyReason.ISLAND_SCOPE_UNCONFIRMED_OPERATION_EXISTS,
            (nextStepDeny as JournalSubmissionDecision.Denied).reasonCode,
        )

        // 另一座岛完全隔离，不受 island_A 的 WAITING_SYNC 阻塞
        assertTrue(journal.canSubmit(keyOtherIsland) is JournalSubmissionDecision.Allowed)

        // 3) 用旧基线快照 ID 尝试对账必须失败
        assertTrue(
            journal.recordReconciliation(keyStep0, 1, observedSnapshotId = "snap_0", observationResult = TargetProgressState.VERIFIED).isFailure,
        )

        // 4) 刷新新快照但结果仍为 UNKNOWN -> 严格拒绝盲重试
        journal.recordReconciliation(keyStep0, 1, observedSnapshotId = "snap_1", observationResult = TargetProgressState.UNKNOWN).getOrThrow()
        val unknownDeny = journal.canSubmit(keyStep0)
        assertTrue(unknownDeny is JournalSubmissionDecision.Denied)
        unknownDeny as JournalSubmissionDecision.Denied
        assertEquals(JournalDenyReason.UNCONFIRMED_UNKNOWN_REQUIRES_RECONCILE, unknownDeny.reasonCode)
        assertTrue(unknownDeny.requiresSnapshotReconciliation)

        // 5) 再次刷新全新快照核实 VERIFIED -> step0 永久禁止重复执行，step1 解除阻塞允许提交
        journal.recordReconciliation(keyStep0, 1, observedSnapshotId = "snap_2", observationResult = TargetProgressState.VERIFIED).getOrThrow()
        val verifiedDeny = journal.canSubmit(keyStep0)
        assertTrue(verifiedDeny is JournalSubmissionDecision.Denied)
        assertEquals(JournalDenyReason.ALREADY_VERIFIED, (verifiedDeny as JournalSubmissionDecision.Denied).reasonCode)

        val step1Allowed = journal.canSubmit(keyStep1)
        assertTrue(step1Allowed is JournalSubmissionDecision.Allowed)
        assertEquals(1, (step1Allowed as JournalSubmissionDecision.Allowed).nextAttemptNumber)

        // 6) 本机 ExecutionJournal 独立 JSON 往返持久化
        val encodedJournal = BlueprintJsonCodec.encodeJournal(journal.snapshot(), pretty = true)
        val decodedJournal = BlueprintJsonCodec.decodeJournal(encodedJournal).getOrThrow()
        assertEquals(journal.snapshot(), decodedJournal)
        assertNotNull(decodedJournal.entries.single().observedSnapshotId)

        // 7) 提交前主动取消（未发送任何触控）允许安全重新发起尝试（attemptNumber 递增）
        val cancelKey = ExecutionOperationKey("island_C", "demo-platform", 1, "p1", 0)
        val firstIntent = journal.recordIntent(cancelKey, requestedAtMs = 20_000L, baselineSnapshotId = "snap_c0").getOrThrow()
        journal.markCancelledBeforeSubmit(cancelKey, firstIntent.attemptNumber, note = "用户取消预览").getOrThrow()
        val retryAfterCancel = journal.canSubmit(cancelKey)
        assertTrue(retryAfterCancel is JournalSubmissionDecision.Allowed)
        assertEquals(2, (retryAfterCancel as JournalSubmissionDecision.Allowed).nextAttemptNumber)
    }

    @Test
    fun `ambiguous multi-candidate object attribution returns UNKNOWN without guessing`() {
        val blueprint = BlueprintDocument(
            schemaVersion = 1,
            blueprintId = "object-ambiguity",
            revision = 1,
            templateMapKey = "2_10000031",
            coordinateVersion = "world-cell-v1",
            metersPerCell = 0.6,
            scope = listOf(GridRect(410, 195, 5, 5)),
            protectedZones = emptyList(),
            defaultPolicy = "KEEP",
            targets = listOf(
                BlueprintTarget("obj_single", "object", 412, 197, 1, 1, BlueprintTargetSet(catalogId = "lamp_post")),
            ),
        )
        val binding = IslandBlueprintBinding("acct_01", "island_A", "2_10000031", "object-ambiguity", 1, 100L)
        val s0 = makeSnapshot("s0", "acct_01", "island_A", 1_000L, emptyMap(), objects = emptyList())
        // 作用域内同时新增两个同型号同形状偏位物件 -> 拒绝一对多猜测，返回 UNKNOWN
        val s1 = makeSnapshot(
            snapshotId = "s1",
            accountKey = "acct_01",
            islandInstanceId = "island_A",
            capturedAtMs = 2_000L,
            terrainCells = emptyMap(),
            objects = listOf(
                ObservedObjectInstance("cand_1", "lamp_post", WorldCell(411, 197), setOf(WorldCell(411, 197))),
                ObservedObjectInstance("cand_2", "lamp_post", WorldCell(413, 197), setOf(WorldCell(413, 197))),
            ),
        )

        val report = ObservationDiffEngine.evaluate(blueprint, binding, s0, s1)
        assertEquals(1, report.objectProgress.totalTargets)
        assertEquals(1, report.objectProgress.unknownCount)
        assertEquals(0, report.objectProgress.verifiedCount)
        assertTrue(DiffFailureCategory.AMBIGUOUS_ATTRIBUTION in report.failureCategories)
        assertTrue("歧义目标不得自动派发补做", report.actionablePendingTargetIds.isEmpty())
    }

    // ========================================================================
    // 测试辅助构造器
    // ========================================================================

    private fun presentTerrain(
        cell: WorldCell,
        buildLevel: Int,
        waterPresent: Boolean? = false,
        operable: Boolean = true,
        blockedReason: String? = null,
    ): TerrainCellObservation = TerrainCellObservation(
        cell = cell,
        availability = LayerAvailability.PRESENT,
        buildLevel = buildLevel,
        rawHeightMeters = buildLevel * 0.6,
        waterPresent = waterPresent,
        operable = operable,
        blockedReason = blockedReason,
        sourceEvidenceId = "ev_${cell.gx}_${cell.gz}",
    )

    private fun makeSnapshot(
        snapshotId: String,
        accountKey: String,
        islandInstanceId: String,
        capturedAtMs: Long,
        terrainCells: Map<WorldCell, TerrainCellObservation>,
        objects: List<ObservedObjectInstance> = emptyList(),
        navVersionId: String = "979558961",
        layers: Map<BlueprintLayerKind, LayerEvidence> = mapOf(
            BlueprintLayerKind.TERRAIN_HEIGHT to LayerEvidence(
                kind = BlueprintLayerKind.TERRAIN_HEIGHT,
                availability = LayerAvailability.PRESENT,
                sourceDigest = "sha256_terrain_$snapshotId",
                capturedAtMs = capturedAtMs,
            ),
            BlueprintLayerKind.OBJECTS to LayerEvidence(
                kind = BlueprintLayerKind.OBJECTS,
                availability = LayerAvailability.PRESENT,
                sourceDigest = "sha256_objects_$snapshotId",
                capturedAtMs = capturedAtMs,
            ),
        ),
    ): BlueprintWorldSnapshot = BlueprintWorldSnapshot(
        snapshotId = snapshotId,
        accountKey = accountKey,
        islandInstanceId = islandInstanceId,
        templateMapKey = "2_10000031",
        gameVersion = "1.0.0-offline-fixture",
        coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
        gridSpec = defaultSpec,
        capturedAtMs = capturedAtMs,
        navVersionId = navVersionId,
        manifestConsistent = true,
        layers = layers,
        terrainCells = terrainCells,
        objects = objects,
    )
}
