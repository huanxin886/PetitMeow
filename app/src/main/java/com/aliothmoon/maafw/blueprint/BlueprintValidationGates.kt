package com.aliothmoon.maafw.blueprint

/**
 * 蓝图静态校验补充门禁（KT-03）。
 * 拆出独立文件以控制 BlueprintContracts.kt 体积，所有异常场景一律回报 BlueprintValidationIssue，严禁抛 require 崩溃。
 */
internal object BlueprintValidationGates {
    /**
     * 校验目标声明的属性与 target.kind 是否匹配：
     * - terrain 目标不得声明 catalogId / rotationDeg；
     * - object 目标不得声明 buildLevel / waterPresent / terrainTag。
     */
    fun validateTargetPropertiesForKind(
        target: BlueprintTarget,
        issues: MutableList<BlueprintValidationIssue>,
    ) {
        val set = target.set
        when (target.kind) {
            BlueprintContractConstants.TARGET_KIND_TERRAIN -> {
                val invalid = buildList {
                    if (set.catalogId != null) add("catalogId")
                    if (set.rotationDeg != null) add("rotationDeg")
                }
                if (invalid.isNotEmpty()) {
                    issues += BlueprintValidationIssue(
                        code = BlueprintValidationErrorCode.INVALID_TARGET_PROPERTY_FOR_KIND,
                        message = "Terrain target ${target.id} declares object-only properties: ${invalid.joinToString(", ")}",
                        targetId = target.id,
                    )
                }
            }

            BlueprintContractConstants.TARGET_KIND_OBJECT -> {
                val invalid = buildList {
                    if (set.buildLevel != null) add("buildLevel")
                    if (set.waterPresent != null) add("waterPresent")
                    if (set.terrainTag != null) add("terrainTag")
                }
                if (invalid.isNotEmpty()) {
                    issues += BlueprintValidationIssue(
                        code = BlueprintValidationErrorCode.INVALID_TARGET_PROPERTY_FOR_KIND,
                        message = "Object target ${target.id} declares terrain-only properties: ${invalid.joinToString(", ")}",
                        targetId = target.id,
                    )
                }
            }
        }
    }

    /**
     * 逐格累积地形属性声明，防止三方及以上同格重叠时漏检后继冲突（例如 T1 设高度、T2 设水体、T3 设相反水体）。
     */
    class TerrainCellClaimTracker {
        private val claimsByCell = HashMap<WorldCell, MutableList<Pair<String, BlueprintTargetSet>>>()

        fun checkAndRecord(
            cell: WorldCell,
            targetId: String,
            targetSet: BlueprintTargetSet,
            issues: MutableList<BlueprintValidationIssue>,
        ) {
            val claims = claimsByCell.getOrPut(cell) { mutableListOf() }
            val conflictingIds = claims
                .asSequence()
                .filter { (prevId, prevSet) -> prevId != targetId && prevSet.conflictsWith(targetSet) }
                .map { it.first }
                .distinct()
                .toList()
            for (prevId in conflictingIds) {
                issues += BlueprintValidationIssue(
                    code = BlueprintValidationErrorCode.CONFLICTING_TARGET_OVERLAP,
                    message = "Terrain target $targetId conflicts with $prevId at (${cell.gx}, ${cell.gz})",
                    targetId = targetId,
                )
            }
            claims += targetId to targetSet
        }
    }
}
