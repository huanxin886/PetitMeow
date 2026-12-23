package com.aliothmoon.maafw.blueprint

import kotlinx.serialization.Serializable

// ============================================================================
// 三方差分数据模型：进度态、错误分类、冲突与输出报告
// ============================================================================

/** 施工进度 8 态，与文档 03 §3 及共享看板冻结契约逐字一致。 */
@Serializable
enum class TargetProgressState {
    ALREADY_PRESENT,
    PENDING,
    UNKNOWN,
    WAITING_SYNC,
    BLOCKED,
    MISPLACED,
    VERIFIED,
    CONFLICT,
}

/** 面向前端/日志的明确错误分类，区分缺层、异步读取、导航切版、跨岛等不同故障。 */
@Serializable
enum class DiffFailureCategory {
    BLUEPRINT_INVALID,
    UNBOUND_ISLAND,
    ISLAND_OR_ACCOUNT_MISMATCH,
    TEMPLATE_MISMATCH,
    COORDINATE_VERSION_MISMATCH,
    SNAPSHOT_INCONSISTENT_ASYNC_READ,
    NAV_VERSION_MISMATCH,
    SNAPSHOT_STALE_OR_REVERSED,
    MISSING_REQUIRED_LAYER,
    INTERPOLATED_OR_UNVERIFIED_DATA,
    PROTECTED_ZONE_CHANGED,
    OUT_OF_SCOPE_UNEXPECTED_CHANGE,
    BASELINE_SATISFIED_REGRESSED,
    AMBIGUOUS_ATTRIBUTION,
}

@Serializable
enum class ConflictKind {
    PROTECTED_ZONE_MODIFIED,
    OUT_OF_SCOPE_MODIFIED,
    BASELINE_SATISFIED_BROKEN,
}

@Serializable
data class UnexpectedChangeConflict(
    val kind: ConflictKind,
    val cell: WorldCell,
    val targetId: String? = null,
    val beforeSummary: String,
    val afterSummary: String,
    val reason: String,
)

@Serializable
data class TerrainCellDiffItem(
    val cell: WorldCell,
    val targetIds: List<String>,
    val state: TargetProgressState,
    val baselineAvailability: LayerAvailability,
    val currentAvailability: LayerAvailability,
    val expectedBuildLevel: Int? = null,
    val baselineBuildLevel: Int? = null,
    val currentBuildLevel: Int? = null,
    val reason: String,
    val evidenceId: String = "",
)

@Serializable
data class ObjectTargetDiffItem(
    val targetId: String,
    val expectedAnchor: WorldCell,
    val expectedFootprint: List<WorldCell>,
    val state: TargetProgressState,
    val footprintConfirmed: Boolean = false,
    val modelPendingVerification: Boolean = false,
    val matchedInstanceId: String? = null,
    val misplacedDeltaGx: Int? = null,
    val misplacedDeltaGz: Int? = null,
    val reason: String,
)

/**
 * 进度双口径计数器：
 * - 目标满足率 = `(ALREADY_PRESENT + VERIFIED) / totalTargets`，分母严格保留 `UNKNOWN`。
 * - 本轮已核实操作 = 仅计本轮有确切归因的 `VERIFIED`（不含 `ALREADY_PRESENT`）。
 */
@Serializable
data class ProgressCounters(
    val totalTargets: Int,
    val alreadyPresentCount: Int,
    val verifiedCount: Int,
    val pendingCount: Int,
    val unknownCount: Int,
    val waitingSyncCount: Int,
    val blockedCount: Int,
    val misplacedCount: Int,
    val conflictCount: Int,
) {
    val satisfiedCount: Int get() = alreadyPresentCount + verifiedCount

    val satisfactionRate: Double
        get() = if (totalTargets == 0) 0.0 else satisfiedCount.toDouble() / totalTargets.toDouble()

    /** 本轮已核实操作数：仅计本轮确切归因的 VERIFIED。 */
    val verifiedInCurrentRoundCount: Int get() = verifiedCount

    companion object {
        fun fromStates(states: Iterable<TargetProgressState>): ProgressCounters {
            var total = 0
            var alreadyPresent = 0
            var verified = 0
            var pending = 0
            var unknown = 0
            var waitingSync = 0
            var blocked = 0
            var misplaced = 0
            var conflict = 0
            for (state in states) {
                total++
                when (state) {
                    TargetProgressState.ALREADY_PRESENT -> alreadyPresent++
                    TargetProgressState.VERIFIED -> verified++
                    TargetProgressState.PENDING -> pending++
                    TargetProgressState.UNKNOWN -> unknown++
                    TargetProgressState.WAITING_SYNC -> waitingSync++
                    TargetProgressState.BLOCKED -> blocked++
                    TargetProgressState.MISPLACED -> misplaced++
                    TargetProgressState.CONFLICT -> conflict++
                }
            }
            return ProgressCounters(
                totalTargets = total,
                alreadyPresentCount = alreadyPresent,
                verifiedCount = verified,
                pendingCount = pending,
                unknownCount = unknown,
                waitingSyncCount = waitingSync,
                blockedCount = blocked,
                misplacedCount = misplaced,
                conflictCount = conflict,
            )
        }
    }
}

/** 三方差分完整输出报告（地形与物件分列计数，冲突暂停绝不抹去已核实分项）。 */
@Serializable
data class ObservationDiffReport(
    val blueprintId: String,
    val revision: Int,
    val baselineSnapshotId: String,
    val currentSnapshotId: String,
    val executionPaused: Boolean,
    val pauseReasons: List<String>,
    val failureCategories: Set<DiffFailureCategory>,
    val terrainProgress: ProgressCounters,
    val objectProgress: ProgressCounters,
    val terrainCellDiffs: List<TerrainCellDiffItem>,
    val objectTargetDiffs: List<ObjectTargetDiffItem>,
    val conflicts: List<UnexpectedChangeConflict>,
    val actionablePendingTargetIds: List<String>,
    val actionablePendingCells: List<WorldCell>,
) {
    /** 无前置阻断且无冲突时才允许继续规划下一步操作。 */
    val canProceedExecution: Boolean get() = !executionPaused
}
