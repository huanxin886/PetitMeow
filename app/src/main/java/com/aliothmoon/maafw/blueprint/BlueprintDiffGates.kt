package com.aliothmoon.maafw.blueprint

import kotlin.math.abs

/**
 * 蓝图三方差分补充门禁（KT-01 / KT-02 / KT-04）。
 * 拆出独立文件以控制 BlueprintContracts.kt 体积，确保每项门禁可独立单测与回退。
 */
internal object BlueprintDiffGates {

    /**
     * KT-04：双快照比较前校验 baseline.gridSpec 与 current.gridSpec 同原点、同米格、同坐标版本。
     * 不一致时直接追加 pauseReason 与 failureCategory，由硬门禁整批暂停，禁止跨网格差分。
     */
    fun validateSnapshotGridSpecs(
        baseline: BlueprintWorldSnapshot,
        current: BlueprintWorldSnapshot,
        pauseReasons: MutableList<String>,
        failureCategories: MutableSet<DiffFailureCategory>,
    ) {
        val g0 = baseline.gridSpec
        val g1 = current.gridSpec
        val originMismatch = g0.originGx != g1.originGx || g0.originGz != g1.originGz
        val metersMismatch = abs(g0.metersPerCell - g1.metersPerCell) > 1e-9
        val coordMismatch = g0.coordinateVersion != g1.coordinateVersion
        if (originMismatch || metersMismatch || coordMismatch) {
            failureCategories += DiffFailureCategory.COORDINATE_VERSION_MISMATCH
            pauseReasons += "Snapshot gridSpec mismatch: " +
                "S0=(origin=${g0.originGx},${g0.originGz}, meters=${g0.metersPerCell}, ver=${g0.coordinateVersion}), " +
                "S1=(origin=${g1.originGx},${g1.originGz}, meters=${g1.metersPerCell}, ver=${g1.coordinateVersion})"
        }
    }

    /**
     * KT-01：严格区分「缺物件层（MISSING/null）」与「已知空层（KNOWN_EMPTY）」。
     * 只有 PRESENT 与 KNOWN_EMPTY 属于可观测可用层；null 按 MISSING 处理，禁止把缺层当空层。
     */
    fun effectiveObjectsAvailability(objectLayerEvidence: LayerEvidence?): LayerAvailability =
        objectLayerEvidence?.availability ?: LayerAvailability.MISSING

    fun isObjectsLayerObservable(availability: LayerAvailability): Boolean =
        availability == LayerAvailability.PRESENT || availability == LayerAvailability.KNOWN_EMPTY

    /**
     * KT-01：记录物件层不可用对应的失败分类。
     */
    fun recordObjectsLayerFailureIfNeeded(
        hasObjectTargets: Boolean,
        objectLayerEvidence: LayerEvidence?,
        failureCategories: MutableSet<DiffFailureCategory>,
    ) {
        if (!hasObjectTargets) return
        when (effectiveObjectsAvailability(objectLayerEvidence)) {
            LayerAvailability.MISSING, LayerAvailability.UNREADABLE ->
                failureCategories += DiffFailureCategory.MISSING_REQUIRED_LAYER
            LayerAvailability.INTERPOLATED, LayerAvailability.UNVERIFIED ->
                failureCategories += DiffFailureCategory.INTERPOLATED_OR_UNVERIFIED_DATA
            LayerAvailability.PRESENT, LayerAvailability.KNOWN_EMPTY -> Unit
        }
    }

    /**
     * KT-02：当基线已满足的物件在当前快照中仍在原占地但属性变为不满足时，
     * 记录 BASELINE_SATISFIED_BROKEN 冲突并交由整批暂停，而不是直接标为 MISPLACED 绕过暂停。
     */
    fun buildInPlaceRegressionConflictItem(
        target: BlueprintTarget,
        expectedAnchor: WorldCell,
        expectedFootprintList: List<WorldCell>,
        matchedBase: ObservedObjectInstance,
        matchedCurr: ObservedObjectInstance,
        mismatchReason: String,
        conflicts: MutableList<UnexpectedChangeConflict>,
        failureCategories: MutableSet<DiffFailureCategory>,
    ): ObjectTargetDiffItem {
        failureCategories += DiffFailureCategory.BASELINE_SATISFIED_REGRESSED
        conflicts += UnexpectedChangeConflict(
            kind = ConflictKind.BASELINE_SATISFIED_BROKEN,
            cell = expectedAnchor,
            targetId = target.id,
            beforeSummary = "${matchedBase.instanceId}@${matchedBase.anchor}",
            afterSummary = "${matchedCurr.instanceId}@${matchedCurr.anchor}",
            reason = "Baseline-satisfied object target ${target.id} regressed in place: $mismatchReason",
        )
        return ObjectTargetDiffItem(
            targetId = target.id,
            expectedAnchor = expectedAnchor,
            expectedFootprint = expectedFootprintList,
            state = TargetProgressState.CONFLICT,
            footprintConfirmed = true,
            matchedInstanceId = matchedCurr.instanceId,
            reason = "Baseline-satisfied object target regressed in place: $mismatchReason",
        )
    }
}
