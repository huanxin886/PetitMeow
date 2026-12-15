package io.github.huanxin886.petitmeow.core.logging

import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable

/** 会话运行生命周期，与业务结局 [SessionOutcome] 严格分离。 */
@Serializable
enum class SessionLifecyclePhase {
    IDLE,
    PREPARING,
    RUNNING,
    STOPPING,
    ENDED,
}

/** 会话最终业务结局；异常进程退出后的未闭合会话必须在冷启恢复时标为 [INTERRUPTED]。 */
@Serializable
enum class SessionOutcome {
    PENDING,
    NOT_RUN,
    COMPLETED,
    COMPLETED_WITH_FAILURES,
    FAILED,
    CANCELLED,
    INTERRUPTED,
}

/** 单个任务实例的权威生命周期状态；同一 `taskInstanceId` 在同一尝试代次下只结算一次。 */
@Serializable
enum class TaskLifecycleStatus {
    PLANNED,
    RUNNING,
    SUCCEEDED,
    FAILED,
    CANCELLED,
    BLOCKED,
    SKIPPED,
}

/** 启动计划中单个任务实例的冻结规格；同名任务通过 [taskInstanceId] 严格隔离。 */
@Serializable
data class PlannedTaskSpec(
    val taskInstanceId: String,
    val taskName: String,
    val label: String = taskName,
    val requiresWorldReady: Boolean = false,
    val providesWorldReady: Boolean = false,
)

/** 迟到结果记录：旧轮次、旧重试代次或已提交终态之后到达的结果，仅记入原记录并标迟到，不污染当前态。 */
@Serializable
data class LateTaskCallback(
    val executionId: String,
    val taskInstanceId: String,
    val taskAttempt: Int?,
    val outcome: EventOutcome,
    val errorCode: String? = null,
    val receivedAtEpochMs: Long,
    val reason: String,
)

/** 单个任务实例在权威快照中的投影。 */
@Serializable
data class TaskInstanceSnapshot(
    val taskInstanceId: String,
    val planIndexOneBased: Int,
    val taskName: String,
    val label: String,
    val status: TaskLifecycleStatus = TaskLifecycleStatus.PLANNED,
    val currentAttempt: Int = 0,
    val retryCount: Int = 0,
    val errorCode: String? = null,
    val causeEventId: String? = null,
    val elapsedMs: Long? = null,
    val durationMs: Long? = null,
    val configHash: String? = null,
    val evidence: Map<String, String> = emptyMap(),
    val lateCallbacks: List<LateTaskCallback> = emptyList(),
)

/**
 * 队列聚合进度摘要。
 *
 * 不变量：
 * - [planned] 只由初始计划实例数决定，同一 `taskInstanceId` 重试绝不增加 [planned]；
 * - [settledCount] 恒等于 `succeeded + failed + cancelled + blocked + skipped`，且已结束不等于已成功；
 * - 展示层序号 [currentTaskOneBasedIndex] 统一采用 1-based，绝不用旧 0-based 开始索引推算成功率；
 * - [settledPermille] 仅表达精确已结束比例，严禁在运行中人为“加半格”。
 */
@Serializable
data class QueueProgressSummary(
    val planned: Int = 0,
    val started: Int = 0,
    val succeeded: Int = 0,
    val failed: Int = 0,
    val cancelled: Int = 0,
    val blocked: Int = 0,
    val skipped: Int = 0,
    val currentTaskOneBasedIndex: Int? = null,
    val currentTaskInstanceId: String? = null,
    val currentTaskName: String? = null,
    val currentTaskLabel: String? = null,
    val currentTaskAttempt: Int? = null,
) {
    val settledCount: Int
        get() = succeeded + failed + cancelled + blocked + skipped

    /** 精确已结算千分比（0..1000）；无总量时返回 null，严禁加半格。 */
    fun settledPermille(): Int? {
        if (planned <= 0) return null
        return ((settledCount.coerceIn(0, planned) * 1_000L) / planned).toInt()
    }

    companion object {
        val EMPTY = QueueProgressSummary()
    }
}

/**
 * 当前任务细粒度进度。
 *
 * 铁律：只有 [Determinate] 且 `totalUnits > 0` 才计算 [percent]；
 * [BoundedWait]（如等待 HUD 300s）与 [Unbounded] 的 [percent] 恒为 `null`，禁止伪造加载百分比。
 */
@Serializable
sealed interface CurrentTaskProgress {
    val percent: Int?

    @Serializable
    @SerialName("determinate")
    data class Determinate(
        val completedUnits: Int,
        val totalUnits: Int,
        val stepLabel: String? = null,
        val elapsedMs: Long? = null,
    ) : CurrentTaskProgress {
        override val percent: Int?
            get() = if (totalUnits > 0) {
                (completedUnits.coerceIn(0, totalUnits) * 100 / totalUnits)
            } else {
                null
            }
    }

    @Serializable
    @SerialName("bounded_wait")
    data class BoundedWait(
        val stage: String,
        val waitedMs: Long,
        val timeoutMs: Long,
        val lastValidStage: String? = null,
    ) : CurrentTaskProgress {
        override val percent: Int?
            get() = null
    }

    @Serializable
    @SerialName("unbounded")
    data class Unbounded(
        val status: String,
        val elapsedMs: Long,
        val lastValidProgress: String? = null,
        val lastErrorCode: String? = null,
    ) : CurrentTaskProgress {
        override val percent: Int?
            get() = null
    }

    /** 纯巡逻进度：只有按序经过检查点并闭合才递增 [completedLaps]，与 [fullRoundTrips] 分开统计。 */
    @Serializable
    @SerialName("patrol")
    data class Patrol(
        val completedLaps: Int,
        val targetLaps: Int? = null,
        val currentLap: Int,
        val checkpoint: String? = null,
        val lastValidMoveAgeMs: Long? = null,
        val longestQualifiedStreak: Int = completedLaps,
        val fullRoundTrips: Int = 0,
    ) : CurrentTaskProgress {
        override val percent: Int?
            get() = targetLaps?.takeIf { it > 0 }?.let { target ->
                (completedLaps.coerceIn(0, target) * 100 / target)
            }
    }

    /** 自定义动作进度：OCR 未命中跳过仅递增 [ocrSkippedCount]，绝不计入 [actualInjections] / [confirmedInjections]。 */
    @Serializable
    @SerialName("custom_action")
    data class CustomAction(
        val currentStepOneBased: Int,
        val totalSteps: Int? = null,
        val stepKind: String,
        val waitedMs: Long? = null,
        val timeoutMs: Long? = null,
        val actualInjections: Int = 0,
        val confirmedInjections: Int = 0,
        val ocrSkippedCount: Int = 0,
    ) : CurrentTaskProgress {
        override val percent: Int?
            get() = totalSteps?.takeIf { it > 0 }?.let { total ->
                ((currentStepOneBased - 1).coerceIn(0, total) * 100 / total)
            }
    }
}

/** 每轮锁定的首要失败原因；一经确立，不得被后续清理异常、切屏重建、权限重连或用户取消覆盖。 */
@Serializable
data class PrimaryFailureCause(
    val eventId: String,
    val stage: String,
    val errorCode: String,
    val module: String,
    val userHintKey: String,
    val nextActionKey: String,
    val evidence: Map<String, String> = emptyMap(),
    val wallTime: String,
    val elapsedMs: Long? = null,
)

/** 日志与诊断通道自身健康状态；发生队列过载或写盘失败时降级并标“诊断记录不完整”，不阻塞控制流。 */
@Serializable
data class DiagnosticsHealth(
    val degraded: Boolean = false,
    val incompleteNoticeKey: String? = null,
    val droppedMetricsCount: Long = 0L,
    val droppedNonCriticalCount: Long = 0L,
    val degradeReason: String? = null,
)

/** 最近确认的显示与采集摘要（缺失字段必须为 null + unknownReason，严禁写 0）。 */
@Serializable
data class DisplaySnapshotSummary(
    val displayId: Int? = null,
    val displayGeneration: Long? = null,
    val frameId: Long? = null,
    val frameAgeMs: Long? = null,
    val requestedSize: String? = null,
    val actualSize: String? = null,
    val readyForBusinessInput: Boolean? = null,
    val errorCode: String? = null,
    val unknownReason: String? = null,
    val flagTier: Int? = null,
    val displayGroupId: Int? = null,
    val creationPath: String? = null,
    val effectiveFlags: String? = null,
)

/** 最近一次授权/启动尝试摘要；即使无任何任务（`executionId == null`）也可独立呈现与导出。 */
@Serializable
data class AuthSnapshotSummary(
    val appSessionId: String,
    val attemptId: String? = null,
    val stage: String,
    val outcome: EventOutcome,
    val errorCode: String? = null,
    val nextAction: String? = null,
    val evidence: Map<String, String> = emptyMap(),
    val wallTime: String,
)

/**
 * 全展示面（任务卡 / 悬浮窗 / 通知 / 诊断报告 / 导出 `progress.json`）唯一订阅的不可变权威快照。
 *
 * 所有消费方通过比对同一 [snapshotRevision] 保证展示口径零漂移。
 */
@Serializable
data class AuthoritativeRunSnapshot(
    val schemaVersion: Int = OBSERVABILITY_SCHEMA_VERSION,
    val snapshotRevision: Long = 0L,
    val appSessionId: String,
    val attemptId: String? = null,
    val executionId: String? = null,
    val sessionPhase: SessionLifecyclePhase = SessionLifecyclePhase.IDLE,
    val sessionOutcome: SessionOutcome = SessionOutcome.PENDING,
    val stopSource: StopSource = StopSource.NONE,
    val primaryFailure: PrimaryFailureCause? = null,
    val queueSummary: QueueProgressSummary = QueueProgressSummary.EMPTY,
    val tasks: List<TaskInstanceSnapshot> = emptyList(),
    val currentTaskProgress: CurrentTaskProgress? = null,
    val diagnosticsHealth: DiagnosticsHealth = DiagnosticsHealth(),
    val displaySummary: DisplaySnapshotSummary? = null,
    val authSummary: AuthSnapshotSummary? = null,
    val startedAtEpochMs: Long? = null,
    val endedAtEpochMs: Long? = null,
    val updatedAtEpochMs: Long = 0L,
    val unclosedFromPreviousProcess: Boolean = false,
    /** 超时/失败后是否有证据证明后续输入数：null=未知/未采集；0=证据确认零输入；>0=实测有后续输入（旧日志回放须如实展示）。 */
    val postTimeoutInputEvidenceCount: Int? = null,
)

/**
 * 纯巡逻顺序检查点圈数状态机。
 *
 * 规则：
 * - 只有按 [orderedCheckpoints] 依次通过并闭合回到末尾检查点才完成一圈；
 * - 完整往返（[fullRoundTrips]）与合格整圈（[completedLaps]）分开计数；
 * - 中断时保留历史最长连续合格圈数 [longestQualifiedStreak]，新一轮验收从 0 圈重计。
 */
class PatrolLapStateMachine(
    private val orderedCheckpoints: List<String>,
    private val targetLaps: Int? = null,
) {
    private var nextCheckpointIdx: Int = 0
    private var completedLaps: Int = 0
    private var longestQualifiedStreak: Int = 0
    private var fullRoundTrips: Int = 0
    private var lastCheckpoint: String? = null
    private var lastValidMoveAgeMs: Long? = null

    fun recordCheckpoint(checkpoint: String, lastValidMoveAgeMs: Long? = null): CurrentTaskProgress.Patrol {
        this.lastValidMoveAgeMs = lastValidMoveAgeMs
        if (orderedCheckpoints.isNotEmpty() && checkpoint == orderedCheckpoints[nextCheckpointIdx]) {
            lastCheckpoint = checkpoint
            nextCheckpointIdx++
            if (nextCheckpointIdx >= orderedCheckpoints.size) {
                completedLaps++
                if (completedLaps > longestQualifiedStreak) {
                    longestQualifiedStreak = completedLaps
                }
                nextCheckpointIdx = 0
            }
        }
        return snapshot()
    }

    fun recordFullRoundTrip(lastValidMoveAgeMs: Long? = null): CurrentTaskProgress.Patrol {
        fullRoundTrips++
        this.lastValidMoveAgeMs = lastValidMoveAgeMs
        return snapshot()
    }

    fun onInterrupted(): CurrentTaskProgress.Patrol {
        if (completedLaps > longestQualifiedStreak) {
            longestQualifiedStreak = completedLaps
        }
        nextCheckpointIdx = 0
        return snapshot()
    }

    fun resetForNewAcceptance(): CurrentTaskProgress.Patrol {
        completedLaps = 0
        fullRoundTrips = 0
        nextCheckpointIdx = 0
        lastCheckpoint = null
        lastValidMoveAgeMs = null
        return snapshot()
    }

    fun snapshot(): CurrentTaskProgress.Patrol = CurrentTaskProgress.Patrol(
        completedLaps = completedLaps,
        targetLaps = targetLaps,
        currentLap = completedLaps + 1,
        checkpoint = lastCheckpoint,
        lastValidMoveAgeMs = lastValidMoveAgeMs,
        longestQualifiedStreak = longestQualifiedStreak,
        fullRoundTrips = fullRoundTrips,
    )
}

/**
 * 权威进度与终态归并器（线程安全、按运行实例串行归并、产出单调 `snapshotRevision`）。
 *
 * 设计红线：
 * 1. 只接收已判定事实，绝不从渲染文本反推成功；
 * 2. 同一 `taskInstanceId` 在同一尝试代次只结算一次，重试不增加总数；
 * 3. 旧 `executionId`、旧 `taskAttempt` 或终态后迟到回调记录为迟到证据，绝不覆盖终态或污染新一轮；
 * 4. 首因失败一旦锁定，切屏重建、权限重连、清理失败或后续取消均不可把失败轮次翻成完成。
 */
class RunProgressAggregator(
    val appSessionId: String,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    private val lock = Any()
    private var revision: Long = 0L

    private val _snapshot = MutableStateFlow(
        AuthoritativeRunSnapshot(
            snapshotRevision = 0L,
            appSessionId = appSessionId,
            updatedAtEpochMs = clock(),
        ),
    )
    val snapshot: StateFlow<AuthoritativeRunSnapshot> = _snapshot.asStateFlow()

    /** 归档的历史轮次快照（按 executionId 索引，支持对旧轮迟到回调追加到原记录而不污染当前轮）。 */
    private val archivedByExecution = LinkedHashMap<String, AuthoritativeRunSnapshot>()

    private var activeTasks = LinkedHashMap<String, TaskInstanceSnapshot>()
    private val startedInstanceIds = LinkedHashSet<String>()

    fun currentSnapshot(): AuthoritativeRunSnapshot = _snapshot.value

    fun snapshotForExecution(executionId: String): AuthoritativeRunSnapshot? = synchronized(lock) {
        val current = _snapshot.value
        if (current.executionId == executionId) current else archivedByExecution[executionId]
    }

    /** 记录无任务或准备期的授权/启动状态；`executionId` 可为 null。 */
    fun recordAuthAttempt(
        attemptId: String?,
        stage: String,
        outcome: EventOutcome,
        errorCode: String? = null,
        nextAction: String? = null,
        evidence: Map<String, String> = emptyMap(),
        wallTime: String = "",
        eventId: String? = null,
        elapsedMs: Long? = null,
    ): AuthoritativeRunSnapshot = synchronized(lock) {
        val cleanEvidence = ObservabilityRedactor.sanitizeEvidence(evidence)
        val auth = AuthSnapshotSummary(
            appSessionId = appSessionId,
            attemptId = attemptId,
            stage = stage,
            outcome = outcome,
            errorCode = errorCode,
            nextAction = nextAction,
            evidence = cleanEvidence,
            wallTime = wallTime,
        )
        val cur = _snapshot.value
        // 仅在尚未启动业务轮次或本轮尚无首因时，将授权/绑定失败写入无任务阶段的 primaryFailure
        val shouldSetPrimary = cur.executionId == null &&
            outcome == EventOutcome.FAILED &&
            !errorCode.isNullOrBlank() &&
            !ObservabilityErrorCode.isDegradableOnly(errorCode)
        val nextPrimary = if (shouldSetPrimary) {
            buildPrimaryFailure(
                eventId = eventId ?: "auth-${revision + 1}",
                stage = stage,
                errorCode = errorCode,
                moduleHint = "access",
                evidence = cleanEvidence,
                wallTime = wallTime,
                elapsedMs = elapsedMs,
                nextActionOverride = nextAction,
            )
        } else if (cur.executionId == null && outcome == EventOutcome.RECOVERED) {
            null
        } else {
            cur.primaryFailure
        }
        publishLocked(
            cur.copy(
                attemptId = attemptId ?: cur.attemptId,
                authSummary = auth,
                primaryFailure = nextPrimary,
            ),
        )
    }

    /**
     * 更新显示与采集摘要；切屏重建不会清除已锁定的失败终态或首因。
     * 当任务结束时虚拟屏已提前释放（新快照 displayId 为空）或同屏仅刷新帧健康字段时，保留本轮建屏期已落盘的
     * flagTier / displayGroupId / creationPath / effectiveFlags，避免拆屏后被 null 覆写抹除。
     */
    fun updateDisplaySummary(summary: DisplaySnapshotSummary): AuthoritativeRunSnapshot = synchronized(lock) {
        val cur = _snapshot.value
        val prev = cur.displaySummary
        val preservePrevMeta = prev != null && (
            summary.displayId == null ||
                (prev.displayId == summary.displayId &&
                    (summary.displayGeneration == null || prev.displayGeneration == summary.displayGeneration))
            )
        val merged = if (preservePrevMeta) {
            DisplaySnapshotSummary(
                displayId = summary.displayId ?: prev.displayId,
                displayGeneration = summary.displayGeneration ?: prev.displayGeneration,
                frameId = summary.frameId ?: prev.frameId,
                frameAgeMs = summary.frameAgeMs ?: prev.frameAgeMs,
                requestedSize = summary.requestedSize ?: prev.requestedSize,
                actualSize = summary.actualSize ?: prev.actualSize,
                readyForBusinessInput = summary.readyForBusinessInput ?: prev.readyForBusinessInput,
                errorCode = summary.errorCode ?: prev.errorCode,
                unknownReason = summary.unknownReason ?: prev.unknownReason,
                flagTier = summary.flagTier ?: prev.flagTier,
                displayGroupId = summary.displayGroupId ?: prev.displayGroupId,
                creationPath = summary.creationPath ?: prev.creationPath,
                effectiveFlags = summary.effectiveFlags ?: prev.effectiveFlags,
            )
        } else {
            summary
        }
        publishLocked(cur.copy(displaySummary = merged))
    }

    /** 同步日志存储的健康与降级状态（不改变业务结局）。 */
    fun updateDiagnosticsHealth(health: DiagnosticsHealth): AuthoritativeRunSnapshot = synchronized(lock) {
        publishLocked(_snapshot.value.copy(diagnosticsHealth = health))
    }

    /** 开启新一轮运行：先归档上一轮，按稳定 `taskInstanceId` 冻结计划列表。 */
    fun beginRun(
        executionId: String,
        attemptId: String? = null,
        plannedTasks: List<PlannedTaskSpec>,
        skippedTasks: List<PlannedTaskSpec> = emptyList(),
        startedAtEpochMs: Long = clock(),
    ): AuthoritativeRunSnapshot = synchronized(lock) {
        val previous = _snapshot.value
        previous.executionId?.let { prevId ->
            archivedByExecution[prevId] = previous
            pruneArchiveLocked()
        }

        activeTasks = LinkedHashMap()
        startedInstanceIds.clear()

        var index = 1
        val usedIds = HashSet<String>()
        fun uniqueId(spec: PlannedTaskSpec, idx: Int): String {
            val base = spec.taskInstanceId.trim().ifEmpty { "${spec.taskName}#$idx" }
            if (usedIds.add(base)) return base
            var suffix = 2
            while (!usedIds.add("$base#$suffix")) suffix++
            return "$base#$suffix"
        }

        for (spec in plannedTasks) {
            val id = uniqueId(spec, index)
            activeTasks[id] = TaskInstanceSnapshot(
                taskInstanceId = id,
                planIndexOneBased = index++,
                taskName = spec.taskName,
                label = spec.label.ifBlank { spec.taskName },
                status = TaskLifecycleStatus.PLANNED,
                currentAttempt = 0,
                retryCount = 0,
            )
        }
        for (spec in skippedTasks) {
            val id = uniqueId(spec, index)
            activeTasks[id] = TaskInstanceSnapshot(
                taskInstanceId = id,
                planIndexOneBased = index++,
                taskName = spec.taskName,
                label = spec.label.ifBlank { spec.taskName },
                status = TaskLifecycleStatus.SKIPPED,
                currentAttempt = 0,
                retryCount = 0,
            )
        }

        val cur = _snapshot.value
        publishLocked(
            AuthoritativeRunSnapshot(
                schemaVersion = OBSERVABILITY_SCHEMA_VERSION,
                snapshotRevision = revision,
                appSessionId = appSessionId,
                attemptId = attemptId ?: cur.attemptId,
                executionId = executionId,
                sessionPhase = SessionLifecyclePhase.PREPARING,
                sessionOutcome = SessionOutcome.PENDING,
                stopSource = StopSource.NONE,
                primaryFailure = null,
                queueSummary = buildQueueSummaryLocked(currentInstanceId = null),
                tasks = activeTasks.values.toList(),
                currentTaskProgress = null,
                diagnosticsHealth = cur.diagnosticsHealth,
                displaySummary = cur.displaySummary,
                authSummary = cur.authSummary,
                startedAtEpochMs = startedAtEpochMs,
                endedAtEpochMs = null,
                updatedAtEpochMs = startedAtEpochMs,
                unclosedFromPreviousProcess = false,
                postTimeoutInputEvidenceCount = null,
            ),
        )
    }

    /** 标记指定任务实例进入运行态；支持同一 `taskInstanceId` 按递增 `taskAttempt` 重试而不增总数。 */
    fun onTaskStarted(
        executionId: String,
        taskInstanceId: String,
        taskAttempt: Int = 1,
        configHash: String? = null,
        receivedAtEpochMs: Long = clock(),
    ): AuthoritativeRunSnapshot = synchronized(lock) {
        val cur = _snapshot.value
        if (cur.executionId != executionId || cur.sessionPhase == SessionLifecyclePhase.ENDED) {
            return@synchronized recordLateCallbackLocked(
                executionId = executionId,
                taskInstanceId = taskInstanceId,
                taskAttempt = taskAttempt,
                outcome = EventOutcome.STARTED,
                errorCode = null,
                receivedAtEpochMs = receivedAtEpochMs,
                reason = if (cur.executionId != executionId) "stale_execution" else "after_session_ended",
            )
        }
        val existing = activeTasks[taskInstanceId] ?: return@synchronized cur
        val effectiveAttempt = taskAttempt.coerceAtLeast(1)
        if (effectiveAttempt < existing.currentAttempt) {
            return@synchronized recordLateCallbackLocked(
                executionId = executionId,
                taskInstanceId = taskInstanceId,
                taskAttempt = effectiveAttempt,
                outcome = EventOutcome.STARTED,
                errorCode = null,
                receivedAtEpochMs = receivedAtEpochMs,
                reason = "stale_attempt_start",
            )
        }
        // 已终态实例只有在显式递增 taskAttempt（重试）时才允许重入运行，否则视为重复/迟到回调
        val isTerminal = existing.status.isTerminal()
        if (isTerminal && effectiveAttempt <= existing.currentAttempt) {
            return@synchronized recordLateCallbackLocked(
                executionId = executionId,
                taskInstanceId = taskInstanceId,
                taskAttempt = effectiveAttempt,
                outcome = EventOutcome.STARTED,
                errorCode = null,
                receivedAtEpochMs = receivedAtEpochMs,
                reason = "duplicate_start_after_terminal",
            )
        }

        startedInstanceIds.add(taskInstanceId)
        activeTasks[taskInstanceId] = existing.copy(
            status = TaskLifecycleStatus.RUNNING,
            currentAttempt = effectiveAttempt,
            retryCount = (effectiveAttempt - 1).coerceAtLeast(0),
            errorCode = null,
            causeEventId = null,
            configHash = configHash ?: existing.configHash,
        )
        publishLocked(
            cur.copy(
                sessionPhase = if (cur.sessionPhase == SessionLifecyclePhase.STOPPING) {
                    SessionLifecyclePhase.STOPPING
                } else {
                    SessionLifecyclePhase.RUNNING
                },
                queueSummary = buildQueueSummaryLocked(currentInstanceId = taskInstanceId),
                tasks = activeTasks.values.toList(),
                currentTaskProgress = null,
            ),
        )
    }

    /** 更新当前运行任务的细粒度进度（BoundedWait/Determinate/Unbounded/Patrol/CustomAction）。 */
    fun updateCurrentTaskProgress(
        executionId: String,
        taskInstanceId: String?,
        progress: CurrentTaskProgress?,
    ): AuthoritativeRunSnapshot = synchronized(lock) {
        val cur = _snapshot.value
        if (cur.executionId != executionId || cur.sessionPhase == SessionLifecyclePhase.ENDED) {
            return@synchronized cur
        }
        if (taskInstanceId != null && cur.queueSummary.currentTaskInstanceId != null &&
            cur.queueSummary.currentTaskInstanceId != taskInstanceId
        ) {
            return@synchronized cur
        }
        publishLocked(cur.copy(currentTaskProgress = progress))
    }

    /**
     * 结算单个任务实例终态。
     *
     * 关键不变量：
     * - 同一 `taskInstanceId` 在同一 `taskAttempt` 下只结算一次，迟到/重复回调标 `late` 记入原记录，绝不改写已提交终态；
     * - `outcome == BLOCKED` 允许对 `taskAttempt == 0` 的未启动任务直接结算并引用 `causeEventId`；
     * - `errorCode == RESULT_MISSING` 按失败结算并锁定首因。
     */
    fun onTaskSettled(
        executionId: String,
        taskInstanceId: String,
        taskAttempt: Int?,
        status: TaskLifecycleStatus,
        eventId: String,
        stage: String = "dispatch",
        errorCode: String? = null,
        causeEventId: String? = null,
        elapsedMs: Long? = null,
        durationMs: Long? = null,
        evidence: Map<String, String> = emptyMap(),
        wallTime: String = "",
        postTimeoutInputEvidenceCount: Int? = null,
        receivedAtEpochMs: Long = clock(),
        isLate: Boolean = false,
    ): AuthoritativeRunSnapshot = synchronized(lock) {
        require(status.isTerminal()) { "onTaskSettled requires terminal TaskLifecycleStatus, got $status" }
        val cur = _snapshot.value
        if (isLate) {
            return@synchronized recordLateCallbackLocked(
                executionId = executionId,
                taskInstanceId = taskInstanceId,
                taskAttempt = taskAttempt,
                outcome = status.toEventOutcome(),
                errorCode = errorCode,
                receivedAtEpochMs = receivedAtEpochMs,
                reason = "marked_late_by_source",
            )
        }
        if (cur.executionId != executionId || cur.sessionPhase == SessionLifecyclePhase.ENDED) {
            return@synchronized recordLateCallbackLocked(
                executionId = executionId,
                taskInstanceId = taskInstanceId,
                taskAttempt = taskAttempt,
                outcome = status.toEventOutcome(),
                errorCode = errorCode,
                receivedAtEpochMs = receivedAtEpochMs,
                reason = if (cur.executionId != executionId) "stale_execution" else "after_session_ended",
            )
        }
        val existing = activeTasks[taskInstanceId] ?: return@synchronized cur
        val incomingAttempt = taskAttempt ?: existing.currentAttempt

        // 校验代次：旧尝试代次的迟到结果绝不覆盖新一轮重试或已结算结果
        if (existing.currentAttempt > 0 && incomingAttempt < existing.currentAttempt) {
            return@synchronized recordLateCallbackLocked(
                executionId = executionId,
                taskInstanceId = taskInstanceId,
                taskAttempt = taskAttempt,
                outcome = status.toEventOutcome(),
                errorCode = errorCode,
                receivedAtEpochMs = receivedAtEpochMs,
                reason = "stale_attempt_result",
            )
        }
        // 已结算实例拒绝二次覆写，记为迟到回调
        if (existing.status.isTerminal()) {
            return@synchronized recordLateCallbackLocked(
                executionId = executionId,
                taskInstanceId = taskInstanceId,
                taskAttempt = taskAttempt,
                outcome = status.toEventOutcome(),
                errorCode = errorCode,
                receivedAtEpochMs = receivedAtEpochMs,
                reason = "already_settled",
            )
        }

        val cleanEvidence = ObservabilityRedactor.sanitizeEvidence(evidence)
        val effectiveErrorCode = when {
            !errorCode.isNullOrBlank() -> errorCode
            status == TaskLifecycleStatus.BLOCKED -> ObservabilityErrorCode.DEPENDENCY_NOT_READY
            else -> null
        }
        val effectiveCauseId = causeEventId ?: if (status == TaskLifecycleStatus.BLOCKED) {
            cur.primaryFailure?.eventId
        } else {
            null
        }
        val finalAttempt = if (status == TaskLifecycleStatus.BLOCKED || status == TaskLifecycleStatus.SKIPPED) {
            existing.currentAttempt
        } else {
            maxOf(existing.currentAttempt, incomingAttempt.coerceAtLeast(1))
        }
        if (finalAttempt > 0) startedInstanceIds.add(taskInstanceId)

        activeTasks[taskInstanceId] = existing.copy(
            status = status,
            currentAttempt = finalAttempt,
            retryCount = (finalAttempt - 1).coerceAtLeast(0),
            errorCode = effectiveErrorCode,
            causeEventId = effectiveCauseId,
            elapsedMs = elapsedMs,
            durationMs = durationMs,
            evidence = cleanEvidence,
        )

        val nextPrimary = if (cur.primaryFailure == null &&
            status == TaskLifecycleStatus.FAILED &&
            !ObservabilityErrorCode.isDegradableOnly(effectiveErrorCode)
        ) {
            buildPrimaryFailure(
                eventId = eventId,
                stage = stage,
                errorCode = effectiveErrorCode ?: ObservabilityErrorCode.RUNNER_FRAMEWORK_FAILED,
                moduleHint = "runner",
                evidence = cleanEvidence,
                wallTime = wallTime,
                elapsedMs = elapsedMs,
            )
        } else {
            cur.primaryFailure
        }

        val nextStopSource = if (status == TaskLifecycleStatus.FAILED &&
            cur.stopSource == StopSource.NONE &&
            effectiveErrorCode == ObservabilityErrorCode.WORLD_HUD_TIMEOUT
        ) {
            StopSource.BUSINESS_FAILURE
        } else {
            cur.stopSource
        }

        val nextCurrentInstance = if (cur.queueSummary.currentTaskInstanceId == taskInstanceId) {
            null
        } else {
            cur.queueSummary.currentTaskInstanceId
        }
        val mergedPostTimeoutInputs = when {
            postTimeoutInputEvidenceCount != null -> postTimeoutInputEvidenceCount
            else -> cur.postTimeoutInputEvidenceCount
        }

        publishLocked(
            cur.copy(
                primaryFailure = nextPrimary,
                stopSource = nextStopSource,
                queueSummary = buildQueueSummaryLocked(currentInstanceId = nextCurrentInstance),
                tasks = activeTasks.values.toList(),
                currentTaskProgress = if (nextCurrentInstance == null) null else cur.currentTaskProgress,
                postTimeoutInputEvidenceCount = mergedPostTimeoutInputs,
            ),
        )
    }

    /**
     * 记录停止来源并进入 STOPPING 态。
     * 业务失败或显示异常已触发停止后，后续 `USER_CANCEL` 不得覆盖原停止来源。
     */
    fun onStopRequested(
        executionId: String,
        source: StopSource,
    ): AuthoritativeRunSnapshot = synchronized(lock) {
        val cur = _snapshot.value
        if (cur.executionId != executionId || cur.sessionPhase == SessionLifecyclePhase.ENDED) {
            return@synchronized cur
        }
        val preservedSource = when {
            cur.stopSource == StopSource.BUSINESS_FAILURE || cur.stopSource == StopSource.DISPLAY_INVALID ->
                cur.stopSource
            cur.primaryFailure != null && source == StopSource.USER_CANCEL ->
                StopSource.BUSINESS_FAILURE
            cur.stopSource == StopSource.NONE -> source
            else -> cur.stopSource
        }
        publishLocked(
            cur.copy(
                sessionPhase = SessionLifecyclePhase.STOPPING,
                stopSource = preservedSource,
            ),
        )
    }

    /**
     * 结束当前轮次并锁定最终结局。
     *
     * 防篡改不变量：
     * - 一旦存在失败任务或已锁定 `primaryFailure`，绝不允许把本轮标为 `COMPLETED`；
     * - 业务失败触发停止（`BUSINESS_FAILURE`/`DISPLAY_INVALID`）绝不允许被后续取消信号改写成 `CANCELLED`；
     * - 已结束轮次再次收到结束回调忽略，不覆盖既有终态。
     */
    fun endRun(
        executionId: String,
        requestedOutcome: SessionOutcome,
        eventId: String? = null,
        stage: String = "session",
        errorCode: String? = null,
        evidence: Map<String, String> = emptyMap(),
        wallTime: String = "",
        endedAtEpochMs: Long = clock(),
    ): AuthoritativeRunSnapshot = synchronized(lock) {
        val cur = _snapshot.value
        if (cur.executionId != executionId || cur.sessionPhase == SessionLifecyclePhase.ENDED) {
            return@synchronized cur
        }

        val cleanEvidence = ObservabilityRedactor.sanitizeEvidence(evidence)
        val hasFailedTask = activeTasks.values.any { it.status == TaskLifecycleStatus.FAILED }
        val hasBlockedTask = activeTasks.values.any { it.status == TaskLifecycleStatus.BLOCKED }
        val hasSucceededTask = activeTasks.values.any { it.status == TaskLifecycleStatus.SUCCEEDED }

        val nextPrimary = if (cur.primaryFailure == null &&
            (requestedOutcome == SessionOutcome.FAILED ||
                requestedOutcome == SessionOutcome.NOT_RUN ||
                requestedOutcome == SessionOutcome.INTERRUPTED) &&
            !errorCode.isNullOrBlank() &&
            !ObservabilityErrorCode.isDegradableOnly(errorCode)
        ) {
            buildPrimaryFailure(
                eventId = eventId ?: "session-end-${revision + 1}",
                stage = stage,
                errorCode = errorCode,
                moduleHint = "runner",
                evidence = cleanEvidence,
                wallTime = wallTime,
                elapsedMs = cur.startedAtEpochMs?.let { (endedAtEpochMs - it).coerceAtLeast(0L) },
            )
        } else {
            cur.primaryFailure
        }

        val finalOutcome = resolveFinalOutcome(
            requested = requestedOutcome,
            stopSource = cur.stopSource,
            hasPrimaryFailure = nextPrimary != null,
            hasFailedTask = hasFailedTask,
            hasBlockedTask = hasBlockedTask,
            hasSucceededTask = hasSucceededTask,
        )

        val ended = publishLocked(
            cur.copy(
                sessionPhase = SessionLifecyclePhase.ENDED,
                sessionOutcome = finalOutcome,
                primaryFailure = nextPrimary,
                queueSummary = buildQueueSummaryLocked(currentInstanceId = null),
                tasks = activeTasks.values.toList(),
                currentTaskProgress = null,
                endedAtEpochMs = endedAtEpochMs,
            ),
        )
        archivedByExecution[executionId] = ended
        pruneArchiveLocked()
        ended
    }

    /** 异常退出重启后把未闭合快照标为 `INTERRUPTED`，保留最后可靠状态，绝不自动续跑。 */
    fun markInterrupted(
        previousSnapshot: AuthoritativeRunSnapshot,
        detectedAtEpochMs: Long = clock(),
        wallTime: String = "",
    ): AuthoritativeRunSnapshot {
        if (previousSnapshot.sessionPhase == SessionLifecyclePhase.ENDED) return previousSnapshot
        val updatedTasks = previousSnapshot.tasks.map { t ->
            if (t.status == TaskLifecycleStatus.RUNNING) {
                t.copy(errorCode = t.errorCode ?: ObservabilityErrorCode.PROCESS_INTERRUPTED)
            } else {
                t
            }
        }
        val primary = previousSnapshot.primaryFailure ?: buildPrimaryFailure(
            eventId = "interrupted-${previousSnapshot.executionId ?: previousSnapshot.appSessionId}",
            stage = "session",
            errorCode = ObservabilityErrorCode.PROCESS_INTERRUPTED,
            moduleHint = "logging",
            evidence = mapOf("lastPhase" to previousSnapshot.sessionPhase.name),
            wallTime = wallTime,
            elapsedMs = null,
        )
        return previousSnapshot.copy(
            snapshotRevision = previousSnapshot.snapshotRevision + 1L,
            sessionPhase = SessionLifecyclePhase.ENDED,
            sessionOutcome = SessionOutcome.INTERRUPTED,
            stopSource = StopSource.SYSTEM_INTERRUPTED,
            primaryFailure = primary,
            tasks = updatedTasks,
            currentTaskProgress = null,
            endedAtEpochMs = detectedAtEpochMs,
            updatedAtEpochMs = detectedAtEpochMs,
            unclosedFromPreviousProcess = true,
        )
    }

    private fun resolveFinalOutcome(
        requested: SessionOutcome,
        stopSource: StopSource,
        hasPrimaryFailure: Boolean,
        hasFailedTask: Boolean,
        hasBlockedTask: Boolean,
        hasSucceededTask: Boolean,
    ): SessionOutcome {
        if (requested == SessionOutcome.NOT_RUN) return SessionOutcome.NOT_RUN
        if (requested == SessionOutcome.INTERRUPTED) return SessionOutcome.INTERRUPTED
        val businessFailureOccurred = hasPrimaryFailure ||
            hasFailedTask ||
            stopSource == StopSource.BUSINESS_FAILURE ||
            stopSource == StopSource.DISPLAY_INVALID
        if (businessFailureOccurred) {
            // 业务失败引起的停止或取消绝不允许显示为 COMPLETED 或被改写成 CANCELLED
            return if (requested == SessionOutcome.COMPLETED_WITH_FAILURES && hasSucceededTask && !hasBlockedTask) {
                SessionOutcome.COMPLETED_WITH_FAILURES
            } else {
                SessionOutcome.FAILED
            }
        }
        if (requested == SessionOutcome.CANCELLED || stopSource == StopSource.USER_CANCEL) {
            return SessionOutcome.CANCELLED
        }
        return if (hasBlockedTask) SessionOutcome.FAILED else requested
    }

    private fun recordLateCallbackLocked(
        executionId: String,
        taskInstanceId: String,
        taskAttempt: Int?,
        outcome: EventOutcome,
        errorCode: String?,
        receivedAtEpochMs: Long,
        reason: String,
    ): AuthoritativeRunSnapshot {
        val late = LateTaskCallback(
            executionId = executionId,
            taskInstanceId = taskInstanceId,
            taskAttempt = taskAttempt,
            outcome = outcome,
            errorCode = errorCode,
            receivedAtEpochMs = receivedAtEpochMs,
            reason = reason,
        )
        val cur = _snapshot.value
        if (cur.executionId == executionId) {
            val existing = activeTasks[taskInstanceId] ?: return cur
            val updated = existing.copy(lateCallbacks = (existing.lateCallbacks + late).takeLast(MAX_LATE_CALLBACKS))
            activeTasks[taskInstanceId] = updated
            return publishLocked(cur.copy(tasks = activeTasks.values.toList()))
        }
        // 旧轮迟到回调写入原归档记录，完全不污染当前正在执行的新一轮
        val archived = archivedByExecution[executionId]
        if (archived != null) {
            val updatedArchived = archived.copy(
                tasks = archived.tasks.map { t ->
                    if (t.taskInstanceId == taskInstanceId) {
                        t.copy(lateCallbacks = (t.lateCallbacks + late).takeLast(MAX_LATE_CALLBACKS))
                    } else {
                        t
                    }
                },
                updatedAtEpochMs = receivedAtEpochMs,
            )
            archivedByExecution[executionId] = updatedArchived
        }
        return cur
    }

    private fun buildQueueSummaryLocked(currentInstanceId: String?): QueueProgressSummary {
        var succeeded = 0
        var failed = 0
        var cancelled = 0
        var blocked = 0
        var skipped = 0
        for (task in activeTasks.values) {
            when (task.status) {
                TaskLifecycleStatus.SUCCEEDED -> succeeded++
                TaskLifecycleStatus.FAILED -> failed++
                TaskLifecycleStatus.CANCELLED -> cancelled++
                TaskLifecycleStatus.BLOCKED -> blocked++
                TaskLifecycleStatus.SKIPPED -> skipped++
                TaskLifecycleStatus.PLANNED, TaskLifecycleStatus.RUNNING -> Unit
            }
        }
        val current = currentInstanceId?.let { activeTasks[it] }
        return QueueProgressSummary(
            planned = activeTasks.size,
            started = startedInstanceIds.size,
            succeeded = succeeded,
            failed = failed,
            cancelled = cancelled,
            blocked = blocked,
            skipped = skipped,
            currentTaskOneBasedIndex = current?.planIndexOneBased,
            currentTaskInstanceId = current?.taskInstanceId,
            currentTaskName = current?.taskName,
            currentTaskLabel = current?.label,
            currentTaskAttempt = current?.currentAttempt?.takeIf { it > 0 },
        )
    }

    private fun buildPrimaryFailure(
        eventId: String,
        stage: String,
        errorCode: String,
        moduleHint: String,
        evidence: Map<String, String>,
        wallTime: String,
        elapsedMs: Long?,
        nextActionOverride: String? = null,
    ): PrimaryFailureCause {
        val desc = ObservabilityErrorCode.describe(
            code = errorCode,
            moduleHint = moduleHint,
            stageHint = stage,
            evidence = evidence,
        )
        return PrimaryFailureCause(
            eventId = eventId,
            stage = stage.ifBlank { desc.stage },
            errorCode = desc.code,
            module = desc.module,
            userHintKey = desc.userHintKey,
            nextActionKey = nextActionOverride?.takeIf { it.isNotBlank() } ?: desc.nextActionKey,
            evidence = evidence,
            wallTime = wallTime,
            elapsedMs = elapsedMs,
        )
    }

    private fun publishLocked(next: AuthoritativeRunSnapshot): AuthoritativeRunSnapshot {
        revision += 1L
        val stamped = next.copy(
            snapshotRevision = revision,
            updatedAtEpochMs = clock(),
        )
        _snapshot.value = stamped
        return stamped
    }

    private fun pruneArchiveLocked() {
        while (archivedByExecution.size > MAX_ARCHIVED_EXECUTIONS) {
            val eldestKey = archivedByExecution.keys.firstOrNull() ?: break
            archivedByExecution.remove(eldestKey)
        }
    }

    private fun TaskLifecycleStatus.isTerminal(): Boolean = when (this) {
        TaskLifecycleStatus.SUCCEEDED,
        TaskLifecycleStatus.FAILED,
        TaskLifecycleStatus.CANCELLED,
        TaskLifecycleStatus.BLOCKED,
        TaskLifecycleStatus.SKIPPED,
        -> true
        TaskLifecycleStatus.PLANNED,
        TaskLifecycleStatus.RUNNING,
        -> false
    }

    private fun TaskLifecycleStatus.toEventOutcome(): EventOutcome = when (this) {
        TaskLifecycleStatus.PLANNED -> EventOutcome.PLANNED
        TaskLifecycleStatus.RUNNING -> EventOutcome.RUNNING
        TaskLifecycleStatus.SUCCEEDED -> EventOutcome.SUCCEEDED
        TaskLifecycleStatus.FAILED -> EventOutcome.FAILED
        TaskLifecycleStatus.CANCELLED -> EventOutcome.CANCELLED
        TaskLifecycleStatus.BLOCKED -> EventOutcome.BLOCKED
        TaskLifecycleStatus.SKIPPED -> EventOutcome.SKIPPED
    }

    private companion object {
        const val MAX_LATE_CALLBACKS = 16
        const val MAX_ARCHIVED_EXECUTIONS = 32
    }
}
