package com.aliothmoon.maafw.blueprint

import kotlin.math.abs

internal enum class ObservationMatchOutcome {
    SATISFIED,
    NOT_SATISFIED,
    INDETERMINATE,
}

internal data class ObservationMatchDetail(
    val outcome: ObservationMatchOutcome,
    val reason: String,
)

internal fun evaluateObjectTargets(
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
                ObservationMatchOutcome.INDETERMINATE -> ObjectTargetDiffItem(
                    targetId = target.id,
                    expectedAnchor = expectedAnchor,
                    expectedFootprint = expectedFootprintList,
                    state = TargetProgressState.UNKNOWN,
                    footprintConfirmed = true,
                    modelPendingVerification = true,
                    matchedInstanceId = matchedCurr.instanceId,
                    reason = "Footprint confirmed; model pending verification: ${attrMatch.reason}",
                )

                ObservationMatchOutcome.NOT_SATISFIED -> {
                    val wasBaselineSatisfied = matchedBase != null &&
                        matchObjectAttributes(matchedBase, target.set).outcome == ObservationMatchOutcome.SATISFIED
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

                ObservationMatchOutcome.SATISFIED -> {
                    val wasAlreadyPresent = matchedBase != null &&
                        matchObjectAttributes(matchedBase, target.set).outcome == ObservationMatchOutcome.SATISFIED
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
        if (matchedBase != null && matchObjectAttributes(matchedBase, target.set).outcome == ObservationMatchOutcome.SATISFIED) {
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
            val pivotAttrMatches = declaredPivotAttr == null || obj.attributes["pivot"] == declaredPivotAttr
            val anchorAttrMatches = declaredAnchorAttr == null || obj.attributes["anchor"] == declaredAnchorAttr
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

internal fun matchTerrainObservation(
    obs: TerrainCellObservation?,
    targetSet: BlueprintTargetSet,
): ObservationMatchDetail {
    if (obs == null) {
        return ObservationMatchDetail(ObservationMatchOutcome.INDETERMINATE, "Missing cell observation (never treated as empty or satisfied)")
    }
    if (obs.availability != LayerAvailability.PRESENT) {
        return ObservationMatchDetail(
            ObservationMatchOutcome.INDETERMINATE,
            "Cell observation availability is ${obs.availability} (missing/interpolated/unverified data cannot verify completion)",
        )
    }
    // 只检查蓝图显式声明的非 null 字段；未声明字段严格按 defaultPolicy = KEEP 忽略
    targetSet.buildLevel?.let { expectedLevel ->
        val actualLevel = obs.buildLevel
            ?: return ObservationMatchDetail(ObservationMatchOutcome.INDETERMINATE, "Missing valid buildLevel observation")
        if (actualLevel != expectedLevel) {
            return ObservationMatchDetail(ObservationMatchOutcome.NOT_SATISFIED, "Observed buildLevel=$actualLevel, expected=$expectedLevel")
        }
    }
    targetSet.waterPresent?.let { expectedWater ->
        val actualWater = obs.waterPresent
            ?: return ObservationMatchDetail(ObservationMatchOutcome.INDETERMINATE, "Missing valid waterPresent observation")
        if (actualWater != expectedWater) {
            return ObservationMatchDetail(ObservationMatchOutcome.NOT_SATISFIED, "Observed waterPresent=$actualWater, expected=$expectedWater")
        }
    }
    targetSet.terrainTag?.let { expectedTag ->
        val actualTag = obs.terrainTag
            ?: return ObservationMatchDetail(ObservationMatchOutcome.INDETERMINATE, "Missing valid terrainTag observation")
        if (actualTag != expectedTag) {
            return ObservationMatchDetail(ObservationMatchOutcome.NOT_SATISFIED, "Observed terrainTag=$actualTag, expected=$expectedTag")
        }
    }
    return ObservationMatchDetail(ObservationMatchOutcome.SATISFIED, "All declared terrain properties satisfied")
}

internal fun matchObjectAttributes(
    obj: ObservedObjectInstance,
    targetSet: BlueprintTargetSet,
): ObservationMatchDetail {
    targetSet.catalogId?.let { expectedCatalog ->
        val actualCatalog = obj.catalogId
            ?: return ObservationMatchDetail(ObservationMatchOutcome.INDETERMINATE, "Missing object catalogId evidence")
        if (actualCatalog != expectedCatalog) {
            return ObservationMatchDetail(ObservationMatchOutcome.NOT_SATISFIED, "Observed catalogId=$actualCatalog, expected=$expectedCatalog")
        }
    }
    targetSet.rotationDeg?.let { expectedRot ->
        val actualRot = obj.rotationDeg
            ?: return ObservationMatchDetail(ObservationMatchOutcome.INDETERMINATE, "Missing object rotationDeg evidence")
        val normActual = ((actualRot % 360) + 360) % 360
        val normExpected = ((expectedRot % 360) + 360) % 360
        if (normActual != normExpected) {
            return ObservationMatchDetail(ObservationMatchOutcome.NOT_SATISFIED, "Observed rotationDeg=$normActual, expected=$normExpected")
        }
    }
    targetSet.extraAttributes?.forEach { (k, expectedVal) ->
        val actualVal = obj.attributes[k]
            ?: return ObservationMatchDetail(ObservationMatchOutcome.INDETERMINATE, "Missing object attribute '$k' evidence")
        if (actualVal != expectedVal) {
            return ObservationMatchDetail(ObservationMatchOutcome.NOT_SATISFIED, "Observed attribute '$k'=$actualVal, expected=$expectedVal")
        }
    }
    return ObservationMatchDetail(ObservationMatchOutcome.SATISFIED, "All declared object properties satisfied")
}

internal fun hasTerrainObservationChanged(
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

internal fun formatTerrainSummary(obs: TerrainCellObservation): String =
    "avail=${obs.availability},level=${obs.buildLevel},water=${obs.waterPresent},tag=${obs.terrainTag}"

internal fun mergeTargetSets(a: BlueprintTargetSet, b: BlueprintTargetSet): BlueprintTargetSet {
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

internal fun hasSameRelativeShape(
    actualFootprint: Set<WorldCell>,
    actualAnchor: WorldCell,
    expectedFootprint: Set<WorldCell>,
    expectedAnchor: WorldCell,
): Boolean {
    val actualRel = actualFootprint.map { WorldCell(it.gx - actualAnchor.gx, it.gz - actualAnchor.gz) }.toSet()
    val expectedRel = expectedFootprint.map { WorldCell(it.gx - expectedAnchor.gx, it.gz - expectedAnchor.gz) }.toSet()
    return actualRel == expectedRel
}

internal fun computeSatisfiedTargetIds(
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
