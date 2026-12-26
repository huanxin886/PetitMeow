package com.aliothmoon.maafw.blueprint

import kotlinx.serialization.Serializable
import kotlin.math.abs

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
        // 使用纯 64 位扫描线统计保护区并集总面积（零逐格分配），阻断巨型保护区引发 OOM/DoS。
        val protectedUnionArea = GridRect.unionAreaLong(blueprint.protectedZones)
        if (protectedUnionArea > BlueprintContractConstants.MAX_TOTAL_PROTECTED_CELLS) {
            issues += BlueprintValidationIssue(
                code = BlueprintValidationErrorCode.INVALID_RECT_DIMENSIONS,
                message = "Protected zones union area $protectedUnionArea exceeds limit (${BlueprintContractConstants.MAX_TOTAL_PROTECTED_CELLS})",
            )
        }

        val targetsById = LinkedHashMap<String, BlueprintTarget>()
        val terrainClaimTracker = BlueprintValidationGates.TerrainCellClaimTracker()
        val claimedObjectCells = HashMap<WorldCell, String>()
        var totalTargetCells = 0L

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
            if (!target.hasValidFootprintCoords()) {
                issues += BlueprintValidationIssue(
                    code = BlueprintValidationErrorCode.COORDINATE_OUT_OF_BOUNDS,
                    message = "Target ${target.id} coordinates overflow 32-bit Int: gx=${target.gx}, gz=${target.gz}, width=${target.width}, height=${target.height}",
                    targetId = target.id,
                )
                continue
            }
            val estCells = target.estimatedCellCountLong()
            if (estCells > BlueprintContractConstants.MAX_TOTAL_BLUEPRINT_CELLS.toLong() ||
                totalTargetCells + estCells > BlueprintContractConstants.MAX_TOTAL_BLUEPRINT_CELLS.toLong()
            ) {
                issues += BlueprintValidationIssue(
                    code = BlueprintValidationErrorCode.INVALID_RECT_DIMENSIONS,
                    message = "Target ${target.id} expands total blueprint cells beyond limit (${BlueprintContractConstants.MAX_TOTAL_BLUEPRINT_CELLS})",
                    targetId = target.id,
                )
                continue
            }

            val cells = target.footprintCells()
            totalTargetCells += cells.size.toLong()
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
        if (!rect.hasValidBounds()) {
            issues += BlueprintValidationIssue(
                code = BlueprintValidationErrorCode.COORDINATE_OUT_OF_BOUNDS,
                message = "$label bounds overflow 32-bit Int: [${rect.gx}, ${rect.gxMaxExclusiveLong})x[${rect.gz}, ${rect.gzMaxExclusiveLong})",
                targetId = targetId,
            )
            return
        }
        if (gridSpec != null) {
            val outOfBounds = rect.gx.toLong() < gridSpec.gxMin.toLong() ||
                rect.gz.toLong() < gridSpec.gzMin.toLong() ||
                rect.gxMaxExclusiveLong > gridSpec.gxMaxExclusiveLong ||
                rect.gzMaxExclusiveLong > gridSpec.gzMaxExclusiveLong
            if (outOfBounds) {
                issues += BlueprintValidationIssue(
                    code = BlueprintValidationErrorCode.COORDINATE_OUT_OF_BOUNDS,
                    message = "$label range [${rect.gx}, ${rect.gxMaxExclusiveLong})x[${rect.gz}, ${rect.gzMaxExclusiveLong}) exceeds snapshot grid",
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
