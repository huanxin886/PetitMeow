package com.aliothmoon.maafw.blueprint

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

            if (m1.outcome == ObservationMatchOutcome.INDETERMINATE) {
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

            if (m1.outcome == ObservationMatchOutcome.SATISFIED) {
                val hasJournalEvidence =
                    latestJournal?.submissionStatus == JournalSubmissionStatus.SUBMITTED_WAITING_SYNC ||
                        latestJournal?.submissionStatus == JournalSubmissionStatus.CONFIRMED_VERIFIED
                val state = when {
                    m0.outcome == ObservationMatchOutcome.SATISFIED -> TargetProgressState.ALREADY_PRESENT
                    m0.outcome == ObservationMatchOutcome.NOT_SATISFIED -> TargetProgressState.VERIFIED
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
            if (m0.outcome == ObservationMatchOutcome.SATISFIED) {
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
}
