package com.aliothmoon.maafw.blueprint

import io.github.huanxin886.petitmeow.core.json.AppJson
import com.aliothmoon.maafw.map.IslandMapRepository
import com.aliothmoon.maafw.map.IslandSummary
import kotlinx.serialization.Serializable
import java.io.File

/** 冲突与未知格处理策略（与 `resource/interface.json` 中 `Blueprint_ConflictPolicy` 对齐）。 */
@Serializable
enum class BlueprintConflictPolicy(val wireValue: String) {
    PAUSE_ON_ANY("pause_on_any"),
    SKIP_UNKNOWN_SAFE_ONLY("skip_unknown_safe_only");

    companion object {
        fun parseOrThrow(raw: String?): BlueprintConflictPolicy {
            if (raw.isNullOrBlank()) return PAUSE_ON_ANY
            return entries.firstOrNull { it.wireValue.equals(raw.trim(), ignoreCase = true) }
                ?: throw IllegalArgumentException(
                    "Invalid conflict_policy '$raw'; expected pause_on_any or skip_unknown_safe_only",
                )
        }
    }
}

/** 蓝图任务执行模式（与 `resource/interface.json` 中 `Blueprint_ExecutionMode` 对齐）。 */
@Serializable
enum class BlueprintExecutionMode(val wireValue: String) {
    DRY_RUN("dry_run"),
    VERIFIED_BATCH("verified_batch");

    companion object {
        fun parseOrThrow(raw: String?): BlueprintExecutionMode {
            if (raw.isNullOrBlank()) return DRY_RUN
            return entries.firstOrNull { it.wireValue.equals(raw.trim(), ignoreCase = true) }
                ?: throw IllegalArgumentException(
                    "Invalid execution_mode '$raw'; expected dry_run or verified_batch",
                )
        }
    }
}

/** 影子测试统计汇总的数据来源（真机实测 vs 合成模拟）。 */
enum class CameraShadowSourceKind {
    REAL_DEVICE,
    SYNTHETIC,
}

/** B3 影子测试单分辨率档位放行门槛校验结果。 */
data class CameraShadowB3GateEvaluation(
    val resolutionProfile: String,
    val passed: Boolean,
    val failureReasons: List<String>,
    val sourceKind: CameraShadowSourceKind = CameraShadowSourceKind.REAL_DEVICE,
)

/** B1/B3 真机视觉标定与影子选格放行门禁状态。 */
@Serializable
data class BlueprintCalibrationGateStatus(
    val status: String,
    val passed: Boolean,
    val dryRunAllowed: Boolean,
    val liveWriteAllowed: Boolean,
    val checkedProfiles: List<String> = emptyList(),
    val requirements: List<String> = emptyList(),
)

/** 分批拓扑规划中的单个安全待执行批次。 */
@Serializable
data class BlueprintPlannedBatch(
    val batchIndex: Int,
    val targetIds: List<String>,
    val cells: List<WorldCell>,
    val cellCount: Int,
)

/** 与蓝图联动的只读岛屿缓存摘要（绝不伪造 world-cell-v1 观测数据）。 */
@Serializable
data class BlueprintIslandCacheContext(
    val islandId: String,
    val displayName: String,
    val objectCount: Int,
    val treeCount: Int,
    val hasPanorama: Boolean,
    val hasWorldSnapshotFile: Boolean,
)

/** 完整机器可读三方差分、保护核验与分批建设计划报告。 */
@Serializable
data class BlueprintDiffAndPlanReport(
    val packMeta: BlueprintPackMeta,
    val snapshotStatus: String,
    val cachedIsland: BlueprintIslandCacheContext? = null,
    val conflictPolicy: BlueprintConflictPolicy,
    val batchLimit: Int,
    val verifyIslandMatch: Boolean,
    val executionPaused: Boolean,
    val pauseReasons: List<String>,
    val warnings: List<String>,
    val failureCategories: Set<DiffFailureCategory>,
    val combinedProgress: ProgressCounters,
    val terrainProgress: ProgressCounters,
    val objectProgress: ProgressCounters,
    val protectedZoneCount: Int,
    val protectedCellCount: Int,
    val protectedZonesIntact: Boolean,
    val hasUnconfirmedJournalEntries: Boolean,
    val conflicts: List<UnexpectedChangeConflict>,
    val topologicalOrder: List<String>,
    val plannedBatches: List<BlueprintPlannedBatch>,
    val skippedUnknownTargetIds: List<String>,
    val calibrationGate: BlueprintCalibrationGateStatus,
    val rawDiff: ObservationDiffReport,
)

/**
 * 星球蓝图安全差分与拓扑分批编排服务。
 *
 * 严格遵循安全红线：
 * 1. 复用既有 [ObservationDiffEngine] 与 [ExecutionJournal]；
 * 2. 缺失 `world-cell-v1` 实测快照时诚实全量标 `UNKNOWN`，绝不把视觉小地图缓存或空数据伪造为 `ALREADY_PRESENT`/`VERIFIED`；
 * 3. 保留完整分母计数（含 `UNKNOWN`），严禁覆盖 `KEEP` 保护区，严禁重放 `WAITING_SYNC`/`UNKNOWN`/`INTENT_RECORDED` 未确认流水；
 * 4. 明确输出 B1/B3 真机视觉标定门禁状态，未通过门禁时仅允许只读预演（`dry_run`）。
 */
class BlueprintDiffService(
    private val packStore: BlueprintPackStore,
    private val piRootProvider: () -> File?,
    private val clockMs: () -> Long = System::currentTimeMillis,
) {
    constructor(piRoot: File, clockMs: () -> Long = System::currentTimeMillis) : this(
        packStore = BlueprintPackStore(piRoot, clockMs),
        piRootProvider = { piRoot },
        clockMs = clockMs,
    )

    /**
     * 对指定或当前激活蓝图包执行三方差分与拓扑分批规划。
     */
    fun evaluate(
        packId: String? = null,
        islandId: String? = null,
        batchLimit: Int = DEFAULT_BATCH_LIMIT,
        conflictPolicy: BlueprintConflictPolicy = BlueprintConflictPolicy.PAUSE_ON_ANY,
        verifyIslandMatch: Boolean = true,
        baselineSnapshot: BlueprintWorldSnapshot? = null,
        currentSnapshot: BlueprintWorldSnapshot? = null,
        binding: IslandBlueprintBinding? = null,
        journal: ExecutionJournal? = null,
        b3GateEvaluations: List<CameraShadowB3GateEvaluation> = emptyList(),
    ): Result<BlueprintDiffAndPlanReport> = runCatching {
        val safeBatchLimit = batchLimit.coerceIn(MIN_BATCH_LIMIT, MAX_BATCH_LIMIT)
        val resolvedPackId = packId?.trim()?.takeIf { it.isNotEmpty() }
            ?: packStore.getActivePackId()
            ?: throw IllegalStateException("No active blueprint pack is selected.")
        val loaded = packStore.loadPack(resolvedPackId)
            ?: throw NoSuchElementException("Blueprint pack not found or unreadable: $resolvedPackId")

        val doc = loaded.document
        val effectiveJournal = journal ?: packStore.loadJournal()
        val piRoot = piRootProvider()
        val cachedIsland = resolveCachedIslandContext(piRoot, islandId)
        val diskSnapshot = if (currentSnapshot == null && piRoot != null && cachedIsland != null) {
            loadWorldSnapshotFileOrNull(piRoot, cachedIsland.islandId)
        } else {
            null
        }

        val warnings = mutableListOf<String>()
        val resolvedCurrent: BlueprintWorldSnapshot
        val resolvedBaseline: BlueprintWorldSnapshot
        val resolvedBinding: IslandBlueprintBinding?
        val snapshotStatus: String

        if (currentSnapshot != null || diskSnapshot != null) {
            resolvedCurrent = currentSnapshot ?: diskSnapshot!!
            resolvedBaseline = baselineSnapshot ?: resolvedCurrent
            resolvedBinding = binding ?: if (!verifyIslandMatch) {
                IslandBlueprintBinding(
                    accountKey = resolvedCurrent.accountKey,
                    islandInstanceId = resolvedCurrent.islandInstanceId,
                    templateMapKey = doc.templateMapKey,
                    blueprintId = doc.blueprintId,
                    revision = doc.revision,
                    boundAtMs = resolvedCurrent.capturedAtMs,
                )
            } else {
                null
            }
            snapshotStatus = if (baselineSnapshot != null && currentSnapshot != null) {
                SNAPSHOT_STATUS_LIVE_PAIR
            } else {
                SNAPSHOT_STATUS_SINGLE_SNAPSHOT
            }
        } else {
            // 严禁把缺失快照伪造为空或已完成：显式构造 MISSING 图层占位快照，让 ObservationDiffEngine 将全量目标标为 UNKNOWN
            val syntheticGrid = computeBoundingGridSpec(doc)
            val now = clockMs()
            val syntheticIsland = cachedIsland?.islandId ?: "unobserved_island"
            val syntheticAccount = "unobserved_account"
            val placeholder = BlueprintWorldSnapshot(
                snapshotId = "missing_world_snapshot",
                accountKey = syntheticAccount,
                islandInstanceId = syntheticIsland,
                templateMapKey = doc.templateMapKey,
                gameVersion = "unknown",
                coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
                gridSpec = syntheticGrid,
                capturedAtMs = now,
                manifestConsistent = true,
                layers = mapOf(
                    BlueprintLayerKind.TERRAIN_HEIGHT to LayerEvidence(
                        kind = BlueprintLayerKind.TERRAIN_HEIGHT,
                        availability = LayerAvailability.MISSING,
                        detail = "No world-cell-v1 terrain snapshot available; all terrain cells must remain UNKNOWN",
                    ),
                    BlueprintLayerKind.OBJECTS to LayerEvidence(
                        kind = BlueprintLayerKind.OBJECTS,
                        availability = LayerAvailability.MISSING,
                        detail = "No world-cell-v1 object snapshot available; all object targets must remain UNKNOWN",
                    ),
                ),
                terrainCells = emptyMap(),
                objects = emptyList(),
            )
            resolvedCurrent = placeholder
            resolvedBaseline = placeholder
            // 缺快照预演时显式绑定合成上下文，让 ObservationDiffEngine 产出逐格 UNKNOWN 明细而不是在绑定前提前短路丢失原因
            resolvedBinding = IslandBlueprintBinding(
                accountKey = syntheticAccount,
                islandInstanceId = syntheticIsland,
                templateMapKey = doc.templateMapKey,
                blueprintId = doc.blueprintId,
                revision = doc.revision,
                boundAtMs = now,
            )
            snapshotStatus = SNAPSHOT_STATUS_MISSING
            warnings += if (cachedIsland != null) {
                "Cached minimap '${cachedIsland.islandId}' has no world-cell-v1 blueprint_snapshot.json; all targets are honestly marked UNKNOWN."
            } else {
                "No cached island world-cell-v1 snapshot found; all targets are honestly marked UNKNOWN."
            }
        }

        val rawDiff = ObservationDiffEngine.evaluate(
            blueprint = doc,
            binding = resolvedBinding,
            baseline = resolvedBaseline,
            current = resolvedCurrent,
            journal = effectiveJournal,
        )

        val combinedStates = rawDiff.terrainCellDiffs.map { it.state } + rawDiff.objectTargetDiffs.map { it.state }
        val combinedProgress = ProgressCounters.fromStates(combinedStates)
        val hasProtectedViolation = rawDiff.conflicts.any { it.kind == ConflictKind.PROTECTED_ZONE_MODIFIED } ||
            DiffFailureCategory.PROTECTED_ZONE_CHANGED in rawDiff.failureCategories
        val unconfirmedEntry = effectiveJournal.findUnconfirmedEntry(
            islandInstanceId = resolvedCurrent.islandInstanceId,
            blueprintId = doc.blueprintId,
            revision = doc.revision,
        )
        val hasUnconfirmed = unconfirmedEntry != null ||
            combinedProgress.waitingSyncCount > 0

        val pauseReasons = ArrayList<String>(rawDiff.pauseReasons)
        if (snapshotStatus == SNAPSHOT_STATUS_MISSING && verifyIslandMatch) {
            pauseReasons += "World-cell-v1 island snapshot missing while verify_island_match=true; live execution blocked."
        }
        if (conflictPolicy == BlueprintConflictPolicy.PAUSE_ON_ANY && combinedProgress.unknownCount > 0) {
            pauseReasons += "Conflict policy 'pause_on_any' paused execution because ${combinedProgress.unknownCount} target(s) are UNKNOWN."
        }

        // 硬红线：任何冲突、保护区改动、未确认流水或蓝图无效，无论 conflictPolicy 为何都必须暂停
        val hardBlocked = rawDiff.executionPaused ||
            rawDiff.conflicts.isNotEmpty() ||
            hasProtectedViolation ||
            hasUnconfirmed ||
            !loaded.validation.valid
        val executionPaused = hardBlocked || pauseReasons.isNotEmpty()

        val skippedUnknownTargets = collectUnknownTargetIds(rawDiff)
        val plannedBatches = if (executionPaused) {
            emptyList()
        } else {
            planTopologicalBatches(
                document = doc,
                islandInstanceId = resolvedCurrent.islandInstanceId,
                topologicalOrder = loaded.validation.topologicalOrder,
                rawDiff = rawDiff,
                journal = effectiveJournal,
                batchLimit = safeBatchLimit,
            )
        }

        val calibrationGate = evaluateCalibrationGate(
            b3Evaluations = b3GateEvaluations,
            hardBlocked = hardBlocked || executionPaused,
        )

        BlueprintDiffAndPlanReport(
            packMeta = loaded.meta,
            snapshotStatus = snapshotStatus,
            cachedIsland = cachedIsland,
            conflictPolicy = conflictPolicy,
            batchLimit = safeBatchLimit,
            verifyIslandMatch = verifyIslandMatch,
            executionPaused = executionPaused,
            pauseReasons = pauseReasons.distinct(),
            warnings = warnings,
            failureCategories = rawDiff.failureCategories,
            combinedProgress = combinedProgress,
            terrainProgress = rawDiff.terrainProgress,
            objectProgress = rawDiff.objectProgress,
            protectedZoneCount = doc.protectedZones.size,
            protectedCellCount = loaded.meta.protectedCellCount,
            protectedZonesIntact = !hasProtectedViolation,
            hasUnconfirmedJournalEntries = hasUnconfirmed,
            conflicts = rawDiff.conflicts,
            topologicalOrder = loaded.validation.topologicalOrder,
            plannedBatches = plannedBatches,
            skippedUnknownTargetIds = skippedUnknownTargets,
            calibrationGate = calibrationGate,
            rawDiff = rawDiff,
        )
    }

    private fun resolveCachedIslandContext(
        piRoot: File?,
        requestedIslandId: String?,
    ): BlueprintIslandCacheContext? {
        if (piRoot == null) return null
        val repo = IslandMapRepository(piRoot)
        val summary: IslandSummary? = if (!requestedIslandId.isNullOrBlank()) {
            require(IslandMapRepository.isSafeIslandId(requestedIslandId)) {
                "Unsafe island_id rejected: $requestedIslandId"
            }
            repo.listIslands().firstOrNull { it.islandId == requestedIslandId }
        } else {
            repo.listIslands().firstOrNull()
        }
        val selected = summary ?: return null
        val snapshotFile = repo.islandDirOrNull(selected.islandId)?.let { File(it, FILE_WORLD_SNAPSHOT) }
        return BlueprintIslandCacheContext(
            islandId = selected.islandId,
            displayName = selected.displayName,
            objectCount = selected.objectCount,
            treeCount = selected.treeCount,
            hasPanorama = selected.hasPanorama,
            hasWorldSnapshotFile = snapshotFile?.isFile == true,
        )
    }

    private fun loadWorldSnapshotFileOrNull(piRoot: File, islandId: String): BlueprintWorldSnapshot? {
        val dir = IslandMapRepository(piRoot).islandDirOrNull(islandId) ?: return null
        val file = File(dir, FILE_WORLD_SNAPSHOT)
        if (!file.isFile) return null
        return runCatching {
            snapshotJson.decodeFromString(BlueprintWorldSnapshot.serializer(), file.readText(Charsets.UTF_8))
        }.getOrNull()
    }

    private fun computeBoundingGridSpec(doc: BlueprintDocument): GridSpec {
        val rects = doc.scope + doc.protectedZones + doc.targets.map { it.boundingRect() }
        if (rects.isEmpty()) return GridSpec.defaultSample()
        val minGx = rects.minOf { it.gx }
        val minGz = rects.minOf { it.gz }
        val maxGxExcl = rects.maxOf { it.gxMaxExclusive }
        val maxGzExcl = rects.maxOf { it.gzMaxExclusive }
        return GridSpec(
            gxMin = minGx,
            gzMin = minGz,
            width = (maxGxExcl - minGx).coerceAtLeast(1),
            height = (maxGzExcl - minGz).coerceAtLeast(1),
            originGx = minGx,
            originGz = minGz,
            metersPerCell = doc.metersPerCell,
            coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
        )
    }

    private fun collectUnknownTargetIds(rawDiff: ObservationDiffReport): List<String> {
        val out = LinkedHashSet<String>()
        for (cellDiff in rawDiff.terrainCellDiffs) {
            if (cellDiff.state == TargetProgressState.UNKNOWN) {
                out.addAll(cellDiff.targetIds)
            }
        }
        for (objDiff in rawDiff.objectTargetDiffs) {
            if (objDiff.state == TargetProgressState.UNKNOWN) {
                out += objDiff.targetId
            }
        }
        return out.toList()
    }

    /**
     * KT-07：向执行流水核对指定目标当前是否允许提交新操作（未确认/等待同步时严禁重复提交）。
     */
    fun canSubmitTarget(
        packId: String? = null,
        islandInstanceId: String,
        targetId: String,
        step: Int = 0,
        journal: ExecutionJournal? = null,
    ): Boolean {
        val resolvedPackId = packId?.trim()?.takeIf { it.isNotEmpty() }
            ?: packStore.getActivePackId()
            ?: return false
        val loaded = packStore.loadPack(resolvedPackId) ?: return false
        val effectiveJournal = journal ?: packStore.loadJournal()
        val key = ExecutionOperationKey(
            islandInstanceId = islandInstanceId,
            blueprintId = loaded.document.blueprintId,
            revision = loaded.document.revision,
            targetId = targetId,
            step = step,
        )
        return effectiveJournal.canSubmit(key) is JournalSubmissionDecision.Allowed
    }

    /**
     * KT-07：将外部回读快照的核对结果写回本机 `ExecutionJournal`（复用既有 5 参 `recordReconciliation`）。
     */
    fun reconcileOperation(
        key: ExecutionOperationKey,
        attemptNumber: Int,
        observedSnapshotId: String,
        observationResult: TargetProgressState,
        note: String = "",
        journal: ExecutionJournal? = null,
        persist: Boolean = journal == null,
    ): Result<ExecutionJournalEntry> {
        val effectiveJournal = journal ?: packStore.loadJournal()
        val entry = effectiveJournal.recordReconciliation(
            key = key,
            attemptNumber = attemptNumber,
            observedSnapshotId = observedSnapshotId,
            observationResult = observationResult,
            note = note,
        )
        if (persist && entry.isSuccess) {
            packStore.saveJournal(effectiveJournal)
        }
        return entry
    }

    private fun planTopologicalBatches(
        document: BlueprintDocument,
        islandInstanceId: String,
        topologicalOrder: List<String>,
        rawDiff: ObservationDiffReport,
        journal: ExecutionJournal,
        batchLimit: Int,
    ): List<BlueprintPlannedBatch> {
        // KT-07：拓扑分批规划前二次通过 ExecutionJournal.canSubmit 门控，防止未确认目标混入可执行批次
        val actionableSet = rawDiff.actionablePendingTargetIds
            .filter { tid ->
                journal.canSubmit(
                    ExecutionOperationKey(
                        islandInstanceId = islandInstanceId,
                        blueprintId = document.blueprintId,
                        revision = document.revision,
                        targetId = tid,
                        step = 0,
                    ),
                ) is JournalSubmissionDecision.Allowed
            }
            .toSet()
        if (actionableSet.isEmpty()) return emptyList()
        val targetById = document.targets.associateBy { it.id }
        val pendingCellsByTarget = HashMap<String, MutableList<WorldCell>>()
        for (diff in rawDiff.terrainCellDiffs) {
            if (diff.state == TargetProgressState.PENDING) {
                for (tid in diff.targetIds) {
                    pendingCellsByTarget.getOrPut(tid) { mutableListOf() } += diff.cell
                }
            }
        }

        val orderedActionable = topologicalOrder.filter { it in actionableSet }
            .ifEmpty { rawDiff.actionablePendingTargetIds }
        val batches = mutableListOf<BlueprintPlannedBatch>()
        var currentTargets = mutableListOf<String>()
        var currentCells = LinkedHashSet<WorldCell>()
        var batchIdx = 1

        fun flush() {
            if (currentTargets.isNotEmpty()) {
                batches += BlueprintPlannedBatch(
                    batchIndex = batchIdx++,
                    targetIds = currentTargets.toList(),
                    cells = currentCells.toList(),
                    cellCount = currentCells.size.coerceAtLeast(currentTargets.size),
                )
                currentTargets = mutableListOf()
                currentCells = LinkedHashSet()
            }
        }

        for (tid in orderedActionable) {
            val target = targetById[tid] ?: continue
            val targetCells = if (target.kind == BlueprintContractConstants.TARGET_KIND_TERRAIN) {
                pendingCellsByTarget[tid].orEmpty()
            } else {
                listOf(WorldCell(target.gx, target.gz))
            }
            if (targetCells.isEmpty()) continue
            if (targetCells.size > batchLimit) {
                // 单目标覆盖超过 batchLimit 时拆成按格切片批次，确保每批格数严格 <= batchLimit
                flush()
                for (chunk in targetCells.chunked(batchLimit)) {
                    batches += BlueprintPlannedBatch(
                        batchIndex = batchIdx++,
                        targetIds = listOf(tid),
                        cells = chunk,
                        cellCount = chunk.size,
                    )
                }
                continue
            }
            if (currentCells.size + targetCells.size > batchLimit && currentTargets.isNotEmpty()) {
                flush()
            }
            currentTargets += tid
            currentCells.addAll(targetCells)
            if (currentCells.size >= batchLimit) {
                flush()
            }
        }
        flush()
        return batches
    }

    private fun evaluateCalibrationGate(
        b3Evaluations: List<CameraShadowB3GateEvaluation>,
        hardBlocked: Boolean,
    ): BlueprintCalibrationGateStatus {
        if (b3Evaluations.isEmpty()) {
            return BlueprintCalibrationGateStatus(
                status = GATE_STATUS_BLOCKED_CALIBRATION,
                passed = false,
                dryRunAllowed = true,
                liveWriteAllowed = false,
                checkedProfiles = emptyList(),
                requirements = listOf(
                    "B1/B3 real-device camera homography calibration has not been verified yet.",
                    "Required before verified_batch live placement: >=100 ground-truth trials per profile, 0 wrong cells, >=90% acceptance rate, axis P95 <= 0.25 cells.",
                    "Read-only dry_run diff & planning remains safely available.",
                ),
            )
        }
        val failedReasons = b3Evaluations.flatMap { eval ->
            buildList {
                if (eval.sourceKind != CameraShadowSourceKind.REAL_DEVICE) {
                    add("[${eval.resolutionProfile}] Synthetic or non-real-device B3 evaluation (${eval.sourceKind}) is rejected.")
                }
                eval.failureReasons.forEach { add("[${eval.resolutionProfile}] $it") }
                if (!eval.passed && eval.failureReasons.isEmpty()) {
                    add("[${eval.resolutionProfile}] B3 resolution gate did not pass.")
                }
            }
        }
        val passed = failedReasons.isEmpty() && b3Evaluations.all {
            it.passed && it.sourceKind == CameraShadowSourceKind.REAL_DEVICE
        }
        return BlueprintCalibrationGateStatus(
            status = if (passed) GATE_STATUS_PASSED else GATE_STATUS_BLOCKED_CALIBRATION,
            passed = passed,
            dryRunAllowed = true,
            liveWriteAllowed = passed && !hardBlocked,
            checkedProfiles = b3Evaluations.map { it.resolutionProfile },
            requirements = failedReasons,
        )
    }

    companion object {
        const val DEFAULT_BATCH_LIMIT = 3
        const val MIN_BATCH_LIMIT = 1
        const val MAX_BATCH_LIMIT = 50
        const val FILE_WORLD_SNAPSHOT = "blueprint_snapshot.json"
        const val SNAPSHOT_STATUS_LIVE_PAIR = "LIVE_BASELINE_AND_CURRENT"
        const val SNAPSHOT_STATUS_SINGLE_SNAPSHOT = "SINGLE_SNAPSHOT_OBSERVED"
        const val SNAPSHOT_STATUS_MISSING = "MISSING_WORLD_SNAPSHOT"
        const val GATE_STATUS_PASSED = "PASSED"
        const val GATE_STATUS_BLOCKED_CALIBRATION = "BLOCKED_CALIBRATION_REQUIRED"

        private val snapshotJson = AppJson.Lenient
    }
}
