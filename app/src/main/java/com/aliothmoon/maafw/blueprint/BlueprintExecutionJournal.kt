package com.aliothmoon.maafw.blueprint

import kotlinx.serialization.Serializable

// ============================================================================
// 本机执行防重日志：ExecutionJournal
// ============================================================================

/**
 * 本机逻辑操作幂等键：5 维联合唯一标识一次施工步骤。
 * 独立于可分享 `BlueprintDocument` 存储，绝不写入蓝图分享文件。
 */
@Serializable
data class ExecutionOperationKey(
    val islandInstanceId: String,
    val blueprintId: String,
    val revision: Int,
    val targetId: String,
    val step: Int,
) {
    init {
        require(islandInstanceId.isNotBlank()) { "islandInstanceId must not be blank" }
        require(blueprintId.isNotBlank()) { "blueprintId must not be blank" }
        require(revision > 0) { "revision must be positive" }
        require(targetId.isNotBlank()) { "targetId must not be blank" }
        require(step >= 0) { "step must be non-negative" }
    }

    fun canonicalKey(): String = "$islandInstanceId::$blueprintId::r$revision::$targetId::s$step"
}

@Serializable
enum class JournalSubmissionStatus {
    INTENT_RECORDED,
    SUBMITTED_WAITING_SYNC,
    CONFIRMED_VERIFIED,
    CONFIRMED_BLOCKED,
    CONFIRMED_MISPLACED,
    CONFIRMED_CONFLICT,
    UNCONFIRMED_UNKNOWN,
    CANCELLED_BEFORE_SUBMIT,
}

@Serializable
data class ExecutionJournalEntry(
    val key: ExecutionOperationKey,
    val attemptNumber: Int,
    val requestedAtMs: Long,
    val submissionStatus: JournalSubmissionStatus,
    val observationResult: TargetProgressState? = null,
    val baselineSnapshotId: String = "",
    val observedSnapshotId: String? = null,
    val note: String = "",
)

@Serializable
enum class JournalDenyReason {
    ALREADY_WAITING_SYNC,
    UNCONFIRMED_UNKNOWN_REQUIRES_RECONCILE,
    INTENT_IN_FLIGHT,
    ALREADY_VERIFIED,
    CONFLICT_PAUSED,
    ISLAND_SCOPE_UNCONFIRMED_OPERATION_EXISTS,
}

sealed class JournalSubmissionDecision {
    data class Allowed(val nextAttemptNumber: Int) : JournalSubmissionDecision()

    data class Denied(
        val reasonCode: JournalDenyReason,
        val message: String,
        val blockingEntry: ExecutionJournalEntry,
        val requiresSnapshotReconciliation: Boolean,
    ) : JournalSubmissionDecision()
}

/** `ExecutionJournal` 可持久化快照（独立文件保存，与可分享蓝图分离）。 */
@Serializable
data class ExecutionJournalSnapshot(
    val schemaVersion: Int = BlueprintContractConstants.SCHEMA_VERSION,
    val entries: List<ExecutionJournalEntry> = emptyList(),
)

/**
 * 本机执行防重日志。
 * 核心红线：当同一逻辑操作或同岛同方案存在 `WAITING_SYNC` / `UNKNOWN` / `INTENT_RECORDED` 未确认记录时，
 * 严禁重复提交，必须先刷新全新快照完成对账。
 */
class ExecutionJournal(
    initialEntries: List<ExecutionJournalEntry> = emptyList(),
) {
    private val entries = initialEntries.toMutableList()

    fun snapshot(): ExecutionJournalSnapshot = ExecutionJournalSnapshot(entries = entries.toList())

    fun allEntries(): List<ExecutionJournalEntry> = entries.toList()

    fun entriesForKey(key: ExecutionOperationKey): List<ExecutionJournalEntry> =
        entries.filter { it.key == key }

    fun latestEntryForKey(key: ExecutionOperationKey): ExecutionJournalEntry? =
        entries.lastOrNull { it.key == key }

    fun latestEntryForTarget(
        islandInstanceId: String,
        blueprintId: String,
        revision: Int,
        targetId: String,
    ): ExecutionJournalEntry? = entries.lastOrNull {
        it.key.islandInstanceId == islandInstanceId &&
            it.key.blueprintId == blueprintId &&
            it.key.revision == revision &&
            it.key.targetId == targetId
    }

    /** 检查某岛屿/方案版本下是否存在未确认的在途/等待同步/未知操作。 */
    fun findUnconfirmedEntry(
        islandInstanceId: String,
        blueprintId: String,
        revision: Int,
    ): ExecutionJournalEntry? {
        val latestByKey = LinkedHashMap<ExecutionOperationKey, ExecutionJournalEntry>()
        for (entry in entries) {
            if (entry.key.islandInstanceId == islandInstanceId &&
                entry.key.blueprintId == blueprintId &&
                entry.key.revision == revision
            ) {
                latestByKey[entry.key] = entry
            }
        }
        return latestByKey.values.firstOrNull { it.isUnconfirmed() }
    }

    /** 提交前防重守卫。 */
    fun canSubmit(key: ExecutionOperationKey): JournalSubmissionDecision {
        val history = entriesForKey(key)
        val latest = history.lastOrNull()
        if (latest != null) {
            when {
                latest.submissionStatus == JournalSubmissionStatus.SUBMITTED_WAITING_SYNC ||
                    latest.observationResult == TargetProgressState.WAITING_SYNC ->
                    return JournalSubmissionDecision.Denied(
                        reasonCode = JournalDenyReason.ALREADY_WAITING_SYNC,
                        message = "Operation ${key.canonicalKey()} is WAITING_SYNC; duplicate submission denied until fresh snapshot reconciliation",
                        blockingEntry = latest,
                        requiresSnapshotReconciliation = true,
                    )

                latest.submissionStatus == JournalSubmissionStatus.UNCONFIRMED_UNKNOWN ||
                    latest.observationResult == TargetProgressState.UNKNOWN ->
                    return JournalSubmissionDecision.Denied(
                        reasonCode = JournalDenyReason.UNCONFIRMED_UNKNOWN_REQUIRES_RECONCILE,
                        message = "Operation ${key.canonicalKey()} has UNCONFIRMED UNKNOWN outcome; blind retry denied until fresh snapshot reconciliation",
                        blockingEntry = latest,
                        requiresSnapshotReconciliation = true,
                    )

                latest.submissionStatus == JournalSubmissionStatus.INTENT_RECORDED ->
                    return JournalSubmissionDecision.Denied(
                        reasonCode = JournalDenyReason.INTENT_IN_FLIGHT,
                        message = "Operation ${key.canonicalKey()} has an in-flight intent record; reconcile or cancel before retrying",
                        blockingEntry = latest,
                        requiresSnapshotReconciliation = true,
                    )

                latest.submissionStatus == JournalSubmissionStatus.CONFIRMED_VERIFIED ||
                    latest.observationResult == TargetProgressState.VERIFIED ->
                    return JournalSubmissionDecision.Denied(
                        reasonCode = JournalDenyReason.ALREADY_VERIFIED,
                        message = "Operation ${key.canonicalKey()} is already VERIFIED; duplicate execution denied",
                        blockingEntry = latest,
                        requiresSnapshotReconciliation = false,
                    )

                latest.submissionStatus == JournalSubmissionStatus.CONFIRMED_CONFLICT ||
                    latest.observationResult == TargetProgressState.CONFLICT ->
                    return JournalSubmissionDecision.Denied(
                        reasonCode = JournalDenyReason.CONFLICT_PAUSED,
                        message = "Operation ${key.canonicalKey()} stopped on CONFLICT; replanning required before resuming",
                        blockingEntry = latest,
                        requiresSnapshotReconciliation = true,
                    )
            }
        }

        // 同岛同方案有其他未确认操作时，禁止盲目推进下一步
        val otherUnconfirmed = findUnconfirmedEntry(key.islandInstanceId, key.blueprintId, key.revision)
        if (otherUnconfirmed != null && otherUnconfirmed.key != key) {
            return JournalSubmissionDecision.Denied(
                reasonCode = JournalDenyReason.ISLAND_SCOPE_UNCONFIRMED_OPERATION_EXISTS,
                message = "Island blueprint has unconfirmed operation ${otherUnconfirmed.key.canonicalKey()}; refresh snapshot to reconcile first",
                blockingEntry = otherUnconfirmed,
                requiresSnapshotReconciliation = true,
            )
        }

        return JournalSubmissionDecision.Allowed(nextAttemptNumber = history.size + 1)
    }

    /** 意图先持久化：先过防重守卫，通过后写入 `INTENT_RECORDED`。 */
    fun recordIntent(
        key: ExecutionOperationKey,
        requestedAtMs: Long,
        baselineSnapshotId: String,
        note: String = "",
    ): Result<ExecutionJournalEntry> {
        when (val decision = canSubmit(key)) {
            is JournalSubmissionDecision.Denied ->
                return Result.failure(IllegalStateException(decision.message))

            is JournalSubmissionDecision.Allowed -> {
                val entry = ExecutionJournalEntry(
                    key = key,
                    attemptNumber = decision.nextAttemptNumber,
                    requestedAtMs = requestedAtMs,
                    submissionStatus = JournalSubmissionStatus.INTENT_RECORDED,
                    observationResult = null,
                    baselineSnapshotId = baselineSnapshotId,
                    note = note,
                )
                entries += entry
                return Result.success(entry)
            }
        }
    }

    /** 将已持久化意图推进为 `SUBMITTED_WAITING_SYNC`（最多发送一次提交）。 */
    fun markSubmitted(
        key: ExecutionOperationKey,
        attemptNumber: Int,
        note: String = "",
    ): Result<ExecutionJournalEntry> {
        val idx = entries.indexOfLast { it.key == key && it.attemptNumber == attemptNumber }
        if (idx < 0) return Result.failure(IllegalArgumentException("Intent entry not found: ${key.canonicalKey()}#$attemptNumber"))
        val current = entries[idx]
        if (current.submissionStatus != JournalSubmissionStatus.INTENT_RECORDED) {
            return Result.failure(IllegalStateException("Only INTENT_RECORDED can transition to submitted; current=${current.submissionStatus}"))
        }
        val updated = current.copy(
            submissionStatus = JournalSubmissionStatus.SUBMITTED_WAITING_SYNC,
            observationResult = TargetProgressState.WAITING_SYNC,
            note = note.ifBlank { current.note },
        )
        entries[idx] = updated
        return Result.success(updated)
    }

    /** 提交前主动取消（未发送任何游戏触控）。 */
    fun markCancelledBeforeSubmit(
        key: ExecutionOperationKey,
        attemptNumber: Int,
        note: String = "",
    ): Result<ExecutionJournalEntry> {
        val idx = entries.indexOfLast { it.key == key && it.attemptNumber == attemptNumber }
        if (idx < 0) return Result.failure(IllegalArgumentException("Intent entry not found: ${key.canonicalKey()}#$attemptNumber"))
        val current = entries[idx]
        if (current.submissionStatus != JournalSubmissionStatus.INTENT_RECORDED) {
            return Result.failure(IllegalStateException("Only INTENT_RECORDED can be cancelled before submit; current=${current.submissionStatus}"))
        }
        val updated = current.copy(
            submissionStatus = JournalSubmissionStatus.CANCELLED_BEFORE_SUBMIT,
            observationResult = TargetProgressState.PENDING,
            note = note.ifBlank { current.note },
        )
        entries[idx] = updated
        return Result.success(updated)
    }

    /**
     * 基于新快照对账回写观察结果。
     * 若新快照 ID 与基线相同，不能宣称已独立核实完成（仍保持等待同步或未知）。
     */
    fun recordReconciliation(
        key: ExecutionOperationKey,
        attemptNumber: Int,
        observedSnapshotId: String,
        observationResult: TargetProgressState,
        note: String = "",
    ): Result<ExecutionJournalEntry> {
        val idx = entries.indexOfLast { it.key == key && it.attemptNumber == attemptNumber }
        if (idx < 0) return Result.failure(IllegalArgumentException("Operation entry not found: ${key.canonicalKey()}#$attemptNumber"))
        val current = entries[idx]
        if (observedSnapshotId.isBlank() || observedSnapshotId == current.baselineSnapshotId) {
            return Result.failure(
                IllegalStateException("Reconciliation requires a fresh snapshot ID distinct from baseline; got observedSnapshotId='$observedSnapshotId'"),
            )
        }
        val newStatus = when (observationResult) {
            TargetProgressState.VERIFIED, TargetProgressState.ALREADY_PRESENT -> JournalSubmissionStatus.CONFIRMED_VERIFIED
            TargetProgressState.WAITING_SYNC -> JournalSubmissionStatus.SUBMITTED_WAITING_SYNC
            TargetProgressState.UNKNOWN -> JournalSubmissionStatus.UNCONFIRMED_UNKNOWN
            TargetProgressState.BLOCKED -> JournalSubmissionStatus.CONFIRMED_BLOCKED
            TargetProgressState.MISPLACED -> JournalSubmissionStatus.CONFIRMED_MISPLACED
            TargetProgressState.CONFLICT -> JournalSubmissionStatus.CONFIRMED_CONFLICT
            TargetProgressState.PENDING -> JournalSubmissionStatus.UNCONFIRMED_UNKNOWN
        }
        // 即便刷新了新快照仍未见预期变化，PENDING 也必须标为 UNCONFIRMED_UNKNOWN（禁止盲试第二次）
        val safeObservation = if (observationResult == TargetProgressState.PENDING) {
            TargetProgressState.UNKNOWN
        } else {
            observationResult
        }
        val updated = current.copy(
            submissionStatus = newStatus,
            observationResult = safeObservation,
            observedSnapshotId = observedSnapshotId,
            note = note.ifBlank { current.note },
        )
        entries[idx] = updated
        return Result.success(updated)
    }

    private fun ExecutionJournalEntry.isUnconfirmed(): Boolean =
        submissionStatus == JournalSubmissionStatus.INTENT_RECORDED ||
            submissionStatus == JournalSubmissionStatus.SUBMITTED_WAITING_SYNC ||
            submissionStatus == JournalSubmissionStatus.UNCONFIRMED_UNKNOWN ||
            observationResult == TargetProgressState.WAITING_SYNC ||
            observationResult == TargetProgressState.UNKNOWN
}
