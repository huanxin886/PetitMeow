package com.aliothmoon.maafw.blueprint

import com.aliothmoon.maafw.project.PiParser
import com.aliothmoon.maafw.project.PiTextResolver
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class BlueprintPackStoreAndDiffServiceTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private lateinit var piRoot: File
    private lateinit var store: BlueprintPackStore
    private lateinit var diffService: BlueprintDiffService
    private var nowMs: Long = 1_700_000_000_000L

    @Before
    fun setUp() {
        piRoot = tempFolder.newFolder("pi")
        store = BlueprintPackStore(piRoot) { nowMs }
        diffService = BlueprintDiffService(store, { piRoot }, { nowMs })
    }

    private fun sampleValidDocument(
        blueprintId: String = "plaza_plan_v1",
        revision: Int = 1,
    ): BlueprintDocument = BlueprintDocument(
        schemaVersion = 1,
        blueprintId = blueprintId,
        revision = revision,
        templateMapKey = "island_template_a",
        coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
        metersPerCell = 0.6,
        scope = listOf(GridRect(400, 200, 12, 12)),
        protectedZones = listOf(GridRect(400, 200, 2, 2)),
        defaultPolicy = BlueprintContractConstants.DEFAULT_POLICY_KEEP,
        targets = listOf(
            BlueprintTarget(
                id = "t_pad",
                kind = BlueprintContractConstants.TARGET_KIND_TERRAIN,
                gx = 403,
                gz = 202,
                width = 2,
                height = 2,
                set = BlueprintTargetSet(buildLevel = 1, terrainTag = "stone"),
            ),
            BlueprintTarget(
                id = "t_lamp",
                kind = BlueprintContractConstants.TARGET_KIND_OBJECT,
                gx = 406,
                gz = 203,
                width = 1,
                height = 1,
                set = BlueprintTargetSet(catalogId = "lamp_01", rotationDeg = 90),
                dependsOn = listOf("t_pad"),
            ),
        ),
    )

    private fun zipEntries(entries: Map<String, String>): ByteArray {
        val baos = ByteArrayOutputStream()
        ZipOutputStream(baos).use { zip ->
            for ((name, content) in entries) {
                zip.putNextEntry(ZipEntry(name))
                zip.write(content.toByteArray(Charsets.UTF_8))
                zip.closeEntry()
            }
        }
        return baos.toByteArray()
    }

    @Test
    fun `importJson stores pack under overrides blueprints and supports export activate and delete`() {
        val doc = sampleValidDocument()
        val raw = BlueprintJsonCodec.encodeBlueprint(doc, pretty = true)

        val imported = store.importJson(
            rawJson = raw,
            name = "Central Plaza",
            source = BlueprintPackSource.USER_UPLOAD,
            activate = true,
            description = "Safe plaza blueprint",
        )
        assertTrue(imported is BlueprintPackImportResult.Success)
        val ok = imported as BlueprintPackImportResult.Success
        assertEquals("plaza_plan_v1", ok.meta.packId)
        assertEquals(BlueprintPackSource.USER_UPLOAD, ok.meta.source)
        assertEquals("island_template_a", ok.meta.islandType)
        assertEquals(2, ok.meta.targetCount)
        assertEquals(5, ok.meta.cellCount)
        assertEquals(4, ok.meta.protectedCellCount)
        assertEquals(64, ok.meta.sha256.length)
        assertTrue(ok.activated)

        val packFile = File(piRoot, "overrides/blueprints/plaza_plan_v1.json")
        val indexFile = File(piRoot, "overrides/blueprints/index.json")
        assertTrue(packFile.isFile)
        assertTrue(indexFile.isFile)
        assertEquals("plaza_plan_v1", store.getActivePackId())

        val exported = store.exportPackJson("plaza_plan_v1").getOrThrow()
        assertFalse(exported.contains("executionJournal"))
        assertFalse(exported.contains("accountKey"))
        assertTrue(exported.contains("world-cell-v1"))

        val deleted = store.deletePack("plaza_plan_v1").getOrThrow()
        assertTrue(deleted.wasActive)
        assertNull(deleted.newActivePackId)
        assertNull(store.getActivePackId())
        assertFalse(packFile.exists())
    }

    @Test
    fun `importJson rejects invalid syntax cycle protected overlap forbidden local fields and UIDs without writing`() {
        val dir = File(piRoot, "overrides/blueprints")

        // 1. 语法错误
        assertTrue(store.importJson("{not valid json").let { it is BlueprintPackImportResult.Failure })

        // 2. 混入本机状态键 executionJournal / accountKey
        val withLocal = """
            {
              "schemaVersion": 1,
              "blueprintId": "bad_local",
              "revision": 1,
              "templateMapKey": "island_a",
              "coordinateVersion": "world-cell-v1",
              "metersPerCell": 0.6,
              "scope": [{"gx": 400, "gz": 200, "width": 4, "height": 4}],
              "targets": [],
              "accountKey": "acct_forbidden"
            }
        """.trimIndent()
        val localRes = store.importJson(withLocal)
        assertTrue(localRes is BlueprintPackImportResult.Failure)
        assertEquals("forbidden_local_execution_field", (localRes as BlueprintPackImportResult.Failure).code)

        // 3. 依赖环
        val cyclicDoc = sampleValidDocument("cyclic_bp").copy(
            targets = listOf(
                BlueprintTarget(
                    id = "a",
                    kind = "terrain",
                    gx = 404,
                    gz = 204,
                    width = 1,
                    height = 1,
                    set = BlueprintTargetSet(buildLevel = 1),
                    dependsOn = listOf("b"),
                ),
                BlueprintTarget(
                    id = "b",
                    kind = "terrain",
                    gx = 405,
                    gz = 204,
                    width = 1,
                    height = 1,
                    set = BlueprintTargetSet(buildLevel = 1),
                    dependsOn = listOf("a"),
                ),
            ),
        )
        val cyclicRes = store.importJson(BlueprintJsonCodec.encodeBlueprint(cyclicDoc))
        assertTrue(cyclicRes is BlueprintPackImportResult.Failure)
        assertEquals("validation_failed", (cyclicRes as BlueprintPackImportResult.Failure).code)

        // 4. 侵犯 KEEP 保护区
        val keepConflictDoc = sampleValidDocument("keep_conflict").copy(
            targets = listOf(
                BlueprintTarget(
                    id = "bad_t",
                    kind = "terrain",
                    gx = 400,
                    gz = 200,
                    width = 1,
                    height = 1,
                    set = BlueprintTargetSet(buildLevel = 2),
                ),
            ),
        )
        assertTrue(store.importJson(BlueprintJsonCodec.encodeBlueprint(keepConflictDoc)) is BlueprintPackImportResult.Failure)

        // 5. 路径穿越 packId 与裸 UID 标识
        val validRaw = BlueprintJsonCodec.encodeBlueprint(sampleValidDocument())
        assertTrue(store.importJson(validRaw, packIdOverride = "../escape") is BlueprintPackImportResult.Failure)
        assertTrue(store.importJson(validRaw, packIdOverride = "Uid_12345678") is BlueprintPackImportResult.Failure)

        // 所有失败均绝不落盘
        assertEquals(0, store.listPacks().size)
        assertEquals(0, dir.listFiles().orEmpty().count { it.name.endsWith(".json") })
    }

    @Test
    fun `importZip supports blueprint json extracts safely and blocks Zip Slip`() {
        val doc = sampleValidDocument("zip_plaza")
        val zipBytes = zipEntries(
            mapOf(
                "pack/blueprint.json" to BlueprintJsonCodec.encodeBlueprint(doc),
                "pack/pack_meta.json" to """{"name":"Zip Plaza","description":"Packaged plaza"}""",
            ),
        )
        val res = store.importStream(zipBytes.inputStream(), fileName = "plaza.zip", activate = true)
        assertTrue(res is BlueprintPackImportResult.Success)
        val ok = res as BlueprintPackImportResult.Success
        assertEquals("Zip Plaza", ok.meta.name)
        assertEquals("Packaged plaza", ok.meta.description)

        // Zip Slip 必须被硬拦且绝不落盘
        val evilZip = zipEntries(
            mapOf(
                "../evil.json" to BlueprintJsonCodec.encodeBlueprint(sampleValidDocument("evil_bp")),
            ),
        )
        val evilRes = store.importZip(evilZip.inputStream())
        assertTrue(evilRes is BlueprintPackImportResult.Failure)
        assertEquals("unsafe_zip", (evilRes as BlueprintPackImportResult.Failure).code)
        assertNull(store.loadPack("evil_bp"))
    }

    @Test
    fun `declarative builder compiles rects lines cells and keep_rects into valid world-cell-v1 blueprint`() {
        val spec = DeclarativeBlueprintSpec(
            packId = "ai_garden",
            name = "AI Garden Walkway",
            islandType = "island_template_b",
            keepRects = listOf(GridRect(410, 210, 3, 3)),
            rects = listOf(
                DeclarativeRectSpec(
                    id = "terrace",
                    gx = 415,
                    gz = 210,
                    width = 3,
                    height = 2,
                    operation = BlueprintPackStore.OP_PLACE_TILE,
                    buildLevel = 1,
                    terrainTag = "brick",
                ),
            ),
            lines = listOf(
                DeclarativeLineSpec(
                    id = "main_path",
                    fromGx = 415,
                    fromGz = 213,
                    toGx = 419,
                    toGz = 213,
                    operation = BlueprintPackStore.OP_PLACE_TILE,
                    terrainTag = "cobble",
                    dependsOn = listOf("terrace"),
                ),
            ),
            cells = listOf(
                DeclarativeCellSpec(
                    id = "bench_1",
                    gx = 419,
                    gz = 214,
                    operation = BlueprintPackStore.OP_PLACE_OBJECT,
                    catalogId = "garden_bench",
                    rotationDeg = 180,
                    dependsOn = listOf("main_path"),
                ),
            ),
        )

        val result = store.upsertDeclarativePack(spec, source = BlueprintPackSource.AI_MCP, activate = true)
        assertTrue(result is BlueprintPackImportResult.Success)
        val ok = result as BlueprintPackImportResult.Success
        assertEquals(BlueprintPackSource.AI_MCP, ok.meta.source)
        assertEquals(BlueprintContractConstants.DEFAULT_POLICY_KEEP, ok.document.defaultPolicy)
        assertEquals(9, ok.meta.protectedCellCount)
        assertEquals(3, ok.meta.targetCount)
        assertEquals(listOf("terrace", "main_path", "bench_1"), ok.validation.topologicalOrder)
        // 未显式声明 waterPresent 的地形目标严格保持 null (KEEP)，绝不填平
        assertNull(ok.document.targets.first { it.id == "terrace" }.set.waterPresent)

        // 若声明式矩形与 keep_rects 冲突，必须硬拒绝
        val conflicting = spec.copy(
            packId = "ai_garden_bad",
            rects = listOf(
                DeclarativeRectSpec(
                    gx = 410,
                    gz = 210,
                    width = 1,
                    height = 1,
                    operation = BlueprintPackStore.OP_CLEAR,
                ),
            ),
        )
        assertTrue(store.upsertDeclarativePack(conflicting) is BlueprintPackImportResult.Failure)
    }

    @Test
    fun `diff service honestly marks all targets UNKNOWN when world snapshot is missing and blocks live write gate`() {
        store.importJson(BlueprintJsonCodec.encodeBlueprint(sampleValidDocument()), activate = true)

        val report = diffService.evaluate(batchLimit = 3).getOrThrow()
        assertEquals(BlueprintDiffService.SNAPSHOT_STATUS_MISSING, report.snapshotStatus)
        assertTrue(report.executionPaused)
        assertEquals(5, report.combinedProgress.totalTargets)
        assertEquals(5, report.combinedProgress.unknownCount)
        assertEquals(0, report.combinedProgress.alreadyPresentCount)
        assertEquals(0, report.combinedProgress.verifiedCount)
        assertEquals(0.0, report.combinedProgress.satisfactionRate, 1e-9)
        assertTrue(report.plannedBatches.isEmpty())
        assertEquals(BlueprintDiffService.GATE_STATUS_BLOCKED_CALIBRATION, report.calibrationGate.status)
        assertTrue(report.calibrationGate.dryRunAllowed)
        assertFalse(report.calibrationGate.liveWriteAllowed)
    }

    @Test
    fun `diff service computes exact 8-state progress topological batches and enforces conflict and journal gates`() {
        val doc = sampleValidDocument("live_bp")
        store.importJson(BlueprintJsonCodec.encodeBlueprint(doc), activate = true)

        val grid = GridSpec(gxMin = 398, gzMin = 198, width = 20, height = 20, originGx = 398, originGz = 198)
        val binding = IslandBlueprintBinding(
            accountKey = "acct_test",
            islandInstanceId = "isle_01",
            templateMapKey = "island_template_a",
            blueprintId = "live_bp",
            revision = 1,
            boundAtMs = nowMs,
        )
        val s0 = BlueprintWorldSnapshot(
            snapshotId = "snap_0",
            accountKey = "acct_test",
            islandInstanceId = "isle_01",
            templateMapKey = "island_template_a",
            gameVersion = "1.0",
            gridSpec = grid,
            capturedAtMs = nowMs - 5_000L,
            layers = mapOf(
                BlueprintLayerKind.TERRAIN_HEIGHT to LayerEvidence(BlueprintLayerKind.TERRAIN_HEIGHT, LayerAvailability.PRESENT),
                BlueprintLayerKind.OBJECTS to LayerEvidence(BlueprintLayerKind.OBJECTS, LayerAvailability.PRESENT),
            ),
            terrainCells = mapOf(
                WorldCell(400, 200) to TerrainCellObservation(WorldCell(400, 200), LayerAvailability.PRESENT, buildLevel = 0, terrainTag = "grass"),
                WorldCell(403, 202) to TerrainCellObservation(WorldCell(403, 202), LayerAvailability.PRESENT, buildLevel = 1, terrainTag = "stone"),
                WorldCell(404, 202) to TerrainCellObservation(WorldCell(404, 202), LayerAvailability.PRESENT, buildLevel = 0, terrainTag = "grass"),
                WorldCell(403, 203) to TerrainCellObservation(WorldCell(403, 203), LayerAvailability.PRESENT, buildLevel = 0, terrainTag = "grass"),
                WorldCell(404, 203) to TerrainCellObservation(WorldCell(404, 203), LayerAvailability.PRESENT, buildLevel = 0, terrainTag = "grass"),
            ),
            objects = emptyList(),
        )
        // S1: (404,202) 核实完工(VERIFIED), (403,203) 仍 PENDING, (404,203) 仍 PENDING
        val s1 = s0.copy(
            snapshotId = "snap_1",
            capturedAtMs = nowMs,
            terrainCells = s0.terrainCells + (
                WorldCell(404, 202) to TerrainCellObservation(WorldCell(404, 202), LayerAvailability.PRESENT, buildLevel = 1, terrainTag = "stone")
            ),
        )

        val okReport = diffService.evaluate(
            packId = "live_bp",
            batchLimit = 1,
            conflictPolicy = BlueprintConflictPolicy.PAUSE_ON_ANY,
            baselineSnapshot = s0,
            currentSnapshot = s1,
            binding = binding,
            b3GateEvaluations = listOf(CameraShadowB3GateEvaluation("720P", passed = true, failureReasons = emptyList())),
        ).getOrThrow()

        assertFalse(okReport.executionPaused)
        assertEquals(5, okReport.combinedProgress.totalTargets)
        assertEquals(1, okReport.combinedProgress.alreadyPresentCount)
        assertEquals(1, okReport.combinedProgress.verifiedCount)
        assertEquals(3, okReport.combinedProgress.pendingCount)
        assertEquals(0, okReport.combinedProgress.unknownCount)
        assertTrue(okReport.protectedZonesIntact)
        // t_lamp 依赖 t_pad，因 t_pad 尚未全部满足，仅 t_pad 的 2 个 PENDING 格可进批次，且 batchLimit=1 拆成 2 批
        assertEquals(2, okReport.plannedBatches.size)
        assertEquals(1, okReport.plannedBatches[0].cellCount)
        assertEquals(1, okReport.plannedBatches[1].cellCount)
        assertTrue(okReport.calibrationGate.liveWriteAllowed)

        // 破坏 KEEP 保护区 -> 即使 skip_unknown_safe_only 也必须硬暂停
        val tamperedS1 = s1.copy(
            terrainCells = s1.terrainCells + (
                WorldCell(400, 200) to TerrainCellObservation(WorldCell(400, 200), LayerAvailability.PRESENT, buildLevel = 2, terrainTag = "dirt")
            ),
        )
        val conflictReport = diffService.evaluate(
            packId = "live_bp",
            conflictPolicy = BlueprintConflictPolicy.SKIP_UNKNOWN_SAFE_ONLY,
            baselineSnapshot = s0,
            currentSnapshot = tamperedS1,
            binding = binding,
        ).getOrThrow()
        assertTrue(conflictReport.executionPaused)
        assertFalse(conflictReport.protectedZonesIntact)
        assertTrue(conflictReport.conflicts.isNotEmpty())
        assertTrue(conflictReport.plannedBatches.isEmpty())

        // ExecutionJournal 存在 WAITING_SYNC 未确认操作 -> 必须硬暂停绝不重放
        val journal = ExecutionJournal()
        val opKey = ExecutionOperationKey("isle_01", "live_bp", 1, "t_pad", 0)
        journal.recordIntent(opKey, nowMs - 1000L, "snap_0").getOrThrow()
        journal.markSubmitted(opKey, 1).getOrThrow()
        val journalBlocked = diffService.evaluate(
            packId = "live_bp",
            conflictPolicy = BlueprintConflictPolicy.SKIP_UNKNOWN_SAFE_ONLY,
            baselineSnapshot = s0,
            currentSnapshot = s1,
            binding = binding,
            journal = journal,
        ).getOrThrow()
        assertTrue(journalBlocked.executionPaused)
        assertTrue(journalBlocked.hasUnconfirmedJournalEntries)
        assertTrue(journalBlocked.plannedBatches.isEmpty())
    }

    @Test
    fun `repository resource interface and blueprint pipeline define PetitPlanetBlueprintBuild safely`() {
        val repoResourceDir = listOf(File("../resource"), File("resource")).firstOrNull {
            File(it, "interface.json").isFile
        }
        assertNotNull("Expected repository resource/ directory", repoResourceDir)
        val ifaceFile = File(repoResourceDir!!, "interface.json")
        val pipelineFile = File(repoResourceDir, "resource/pipeline/blueprint.json")
        assertTrue(pipelineFile.isFile)

        val resolver = object : PiTextResolver {
            override fun label(raw: String?): String? = raw
            override fun description(raw: String?): String? = raw
        }
        val parsedFile = PiParser.parseFile("interface.json", ifaceFile.readText(Charsets.UTF_8), resolver)
        val bpTask = parsedFile.tasks.firstOrNull { it.name == "PetitPlanetBlueprintBuild" }
        assertNotNull(bpTask)
        assertEquals("PetitPlanetBlueprintBuild", bpTask!!.entry)
        assertEquals(listOf("mapping"), bpTask.groups)
        assertEquals(
            listOf(
                "Blueprint_Source",
                "Blueprint_ExecutionMode",
                "Blueprint_BatchLimit",
                "Blueprint_ConflictPolicy",
                "Blueprint_VerifyIslandMatch",
            ),
            bpTask.optionNames,
        )
        for (optKey in bpTask.optionNames) {
            assertTrue("Missing option $optKey in interface.json", optKey in parsedFile.options)
        }

        val pipelineObj = Json.parseToJsonElement(pipelineFile.readText(Charsets.UTF_8)).jsonObject
        val actionNode = pipelineObj["PetitPlanetBlueprintBuild"]!!.jsonObject
        val params = actionNode["custom_action_param"]!!.jsonObject
        assertEquals("active_pack", params["blueprint_source"]!!.jsonPrimitive.content)
        assertEquals("dry_run", params["execution_mode"]!!.jsonPrimitive.content)
        assertEquals("3", params["batch_limit"]!!.jsonPrimitive.content)
        assertEquals("pause_on_any", params["conflict_policy"]!!.jsonPrimitive.content)
        assertEquals("true", params["verify_island_match"]!!.jsonPrimitive.content)
    }

    @Test
    fun `index recovers from bak and blocks silent overwrite on dual corruption`() {
        val doc = sampleValidDocument(blueprintId = "guarded_pack")
        val imported = store.importJson(
            rawJson = BlueprintJsonCodec.encodeBlueprint(doc, pretty = true),
            name = "Guarded Pack",
            source = BlueprintPackSource.USER_UPLOAD,
            packIdOverride = "guarded_pack",
            activate = true,
        )
        assertTrue("Expected Success, got $imported", imported is BlueprintPackImportResult.Success)

        val root = store.blueprintsRootOrNull()!!
        val indexFile = File(root, BlueprintPackStore.FILE_INDEX)
        val backupFile = AtomicFileStore.backupFileFor(indexFile)
        assertTrue(indexFile.isFile)
        assertTrue(backupFile.isFile)

        // 破坏主索引文件 -> 自动从 .bak 恢复并保持蓝图包列表完整
        indexFile.writeText("{corrupt-primary", Charsets.UTF_8)
        val recovered = store.listPacks()
        assertEquals(1, recovered.size)
        assertEquals("guarded_pack", recovered.first().packId)
        assertFalse(store.isIndexPersistBlocked)

        // 主备双损坏 -> 隔离留证并阻断写盘，绝不静默归零覆写
        indexFile.writeText("{corrupt-primary-2", Charsets.UTF_8)
        backupFile.writeText("{corrupt-backup-2", Charsets.UTF_8)
        assertTrue(store.listPacks().isEmpty())
        assertTrue(store.isIndexPersistBlocked)
        assertNotNull(store.lastIndexStorageError.value)
        val blockedImport = store.importJson(
            rawJson = BlueprintJsonCodec.encodeBlueprint(doc, pretty = true),
            name = "Blocked Pack",
            source = BlueprintPackSource.USER_UPLOAD,
            packIdOverride = "blocked_pack",
            activate = true,
        )
        assertTrue(blockedImport is BlueprintPackImportResult.Failure)
        assertEquals("io_error", (blockedImport as BlueprintPackImportResult.Failure).code)
        assertFalse("Index must not be silently rewritten while dual-corrupted", indexFile.exists())
    }

    @Test
    fun `importJson blocks overflowing or oversized protected zones without writing and deduplicates overlapping protected area`() {
        val dir = File(piRoot, "overrides/blueprints")

        // 1. 32 位溢出的 protected 矩形必须在导入阶段硬拒绝且绝不落盘
        val overflowJson = """
            {
              "schemaVersion": 1,
              "blueprintId": "overflow_prot",
              "revision": 1,
              "templateMapKey": "island_a",
              "coordinateVersion": "world-cell-v1",
              "metersPerCell": 0.6,
              "scope": [{"gx": 0, "gz": 0, "width": 10, "height": 10}],
              "protected": [{"gx": 2147483640, "gz": 0, "width": 20, "height": 5}],
              "targets": []
            }
        """.trimIndent()
        assertTrue(store.importJson(overflowJson) is BlueprintPackImportResult.Failure)

        // 2. 超大面积保护区（1000 x 1000）必须在零逐格分配下硬拒绝且绝不落盘
        val hugeProtJson = """
            {
              "schemaVersion": 1,
              "blueprintId": "huge_prot",
              "revision": 1,
              "templateMapKey": "island_a",
              "coordinateVersion": "world-cell-v1",
              "metersPerCell": 0.6,
              "scope": [{"gx": 0, "gz": 0, "width": 10, "height": 10}],
              "protected": [{"gx": 0, "gz": 0, "width": 1000, "height": 1000}],
              "targets": []
            }
        """.trimIndent()
        assertTrue(store.importJson(hugeProtJson) is BlueprintPackImportResult.Failure)
        assertEquals(0, store.listPacks().size)
        assertEquals(0, dir.listFiles().orEmpty().count { it.name.endsWith(".json") })

        // 3. 合法重叠保护区精确去重计数：4x4 + 4x4 - 2x2 = 28 格
        val overlapDoc = sampleValidDocument("overlap_prot").copy(
            scope = listOf(GridRect(400, 200, 20, 20)),
            protectedZones = listOf(
                GridRect(400, 200, 4, 4),
                GridRect(402, 202, 4, 4),
            ),
            targets = listOf(
                BlueprintTarget(
                    id = "t_safe",
                    kind = BlueprintContractConstants.TARGET_KIND_TERRAIN,
                    gx = 410,
                    gz = 210,
                    width = 2,
                    height = 2,
                    set = BlueprintTargetSet(buildLevel = 1),
                ),
            ),
        )
        val okRes = store.importJson(BlueprintJsonCodec.encodeBlueprint(overlapDoc))
        assertTrue("Expected overlapping valid protected zones to succeed: $okRes", okRes is BlueprintPackImportResult.Success)
        assertEquals(28, (okRes as BlueprintPackImportResult.Success).meta.protectedCellCount)
    }
}
