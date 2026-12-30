package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.maa.MaaStatus
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import java.util.concurrent.atomic.AtomicBoolean

/** 派发端对单条计划任务的标准化输入（特权与无障碍双路径共用）。 */
data class DispatchTaskSpec(
    val index: Int,
    val taskName: String,
    val entry: String,
    val taskInstanceId: String,
    val taskAttempt: Int = 1,
    val providesWorldReady: Boolean = false,
    val requiresWorldReady: Boolean = false,
    val taskCategory: TaskCategory = TaskCategory.BUSINESS,
)

/** 执行端派发单个任务前的放行判定。 */
sealed interface DispatchDecision {
    /** 本轮已收到用户取消，停止派发剩余任务。 */
    data object CancelRun : DispatchDecision

    /** 满足前置依赖与显示代次约束，可以向 MaaTasker 投递。 */
    data object ExecuteTask : DispatchDecision

    /** 计划无前置启动任务，先对当前实时画面执行零点击主世界就绪探针，不得沿用历史成功。 */
    data object RequireLiveWorldProbe : DispatchDecision

    /** 依赖未就绪或显示代次失效，零 PostTask、零业务触控，直接标 BLOCKED 并引用首因。 */
    data class BlockTask(
        val outcome: TaskOutcomeWire,
        val needTouchCleanup: Boolean,
    ) : DispatchDecision
}

/** 单任务执行完成后的权威结算结果。 */
data class SettledTaskDecision(
    val outcome: TaskOutcomeWire,
    val needTouchCleanup: Boolean,
    val haltRemainingTasks: Boolean,
)

/**
 * 特权路径（[com.aliothmoon.maafw.remote.MaaRunner]）与无障碍路径（[LocalAccessibilityRunnerPort]）
 * 共用的任务结果判定与依赖阻断状态机。
 *
 * 设计不变量：
 * 1. 控制路径在派发下一任务前同步判定，绝不依赖 DROP_OLDEST 事件流、UI 协程或日志写盘。
 * 2. 主世界就绪证据严格绑定 `(executionId, displayGeneration)`，跨轮或重建屏即作废。
 * 3. 首因锁定优先：业务失败引发的 PostStop 记为 [StopOrigin.BUSINESS_FAILURE]，不被迟到用户取消覆盖。
 * 4. 清理异常只作为次要证据保留，不覆盖首因错误码。
 */
class RunDispatchCoordinator(
    val executionId: String,
    val frozenDisplayGeneration: Long = 0L,
    val strictDisplayGeneration: Boolean = false,
) {
    private val stateLock = Any()
    private val userStopRequested = AtomicBoolean(false)
    private val failureStopRequested = AtomicBoolean(false)

    @Volatile
    private var activeFrozenDisplayGeneration: Long = frozenDisplayGeneration

    /** 当前生效的冻结显示代次（L4 受控重建虚拟屏后会原子切换到新代次）。 */
    val currentFrozenDisplayGeneration: Long
        get() = activeFrozenDisplayGeneration

    @Volatile
    private var failureStopReason: String? = null

    @Volatile
    var worldReadyConfirmed: Boolean = false
        private set

    @Volatile
    var worldReadyDisplayGeneration: Long? = null
        private set

    @Volatile
    var worldProviderFailed: Boolean = false
        private set

    @Volatile
    var primaryErrorCode: String? = null
        private set

    @Volatile
    var primaryCauseEventId: String? = null
        private set

    @Volatile
    var stopOrigin: StopOrigin = StopOrigin.NONE
        private set

    private var sourceSeqCounter: Long = 0L
    private val settledOutcomes = mutableListOf<TaskOutcomeWire>()
    private val cleanupErrors = mutableListOf<String>()

    fun markUserStopRequested() {
        synchronized(stateLock) {
            userStopRequested.set(true)
            // 已锁定业务失败或显示无效首因时，迟到的用户停止绝不覆盖 stopOrigin
            if (primaryCauseEventId == null && stopOrigin == StopOrigin.NONE) {
                stopOrigin = StopOrigin.USER_CANCEL
            }
        }
    }

    /**
     * 标记系统/配置硬拒收等业务失败熔断停机：与用户手动取消严格隔离，
     * 立即锁定首因 [errorCode] 与 [StopOrigin.BUSINESS_FAILURE]（或指定非取消源），防止被误记为 `USER_CANCEL`。
     */
    fun markBusinessFailureStopRequested(
        errorCode: String,
        reason: String = "",
        origin: StopOrigin = StopOrigin.BUSINESS_FAILURE,
    ) {
        val normalizedCode = errorCode.trim().ifBlank { RunErrorCode.FRAMEWORK_TASK_FAILED }
        val normalizedOrigin = if (origin == StopOrigin.NONE || origin == StopOrigin.USER_CANCEL) {
            StopOrigin.BUSINESS_FAILURE
        } else {
            origin
        }
        synchronized(stateLock) {
            failureStopRequested.set(true)
            if (failureStopReason.isNullOrBlank() && reason.isNotBlank()) {
                failureStopReason = reason.trim()
            }
            if (primaryCauseEventId == null) {
                val (_, eventId) = nextEventMeta()
                primaryErrorCode = normalizedCode
                primaryCauseEventId = eventId
                stopOrigin = normalizedOrigin
            }
        }
    }

    fun isUserStopRequested(): Boolean = userStopRequested.get()

    fun isFailureStopRequested(): Boolean = failureStopRequested.get()

    fun recordCleanupError(detail: String) {
        if (detail.isNotBlank()) {
            cleanupErrors += detail
        }
    }

    fun outcomes(): List<TaskOutcomeWire> = settledOutcomes.toList()

    fun resolveTaskInstanceId(index: Int, rawInstanceId: String, taskName: String): String =
        rawInstanceId.takeIf(String::isNotBlank) ?: "$executionId:$index:$taskName"

    private fun nextEventMeta(): Pair<Long, String> {
        val seq = ++sourceSeqCounter
        return seq to "$executionId:runner:$seq"
    }

    private fun lockPrimaryFailure(errorCode: String, eventId: String, origin: StopOrigin) {
        synchronized(stateLock) {
            if (primaryCauseEventId == null) {
                primaryErrorCode = errorCode
                primaryCauseEventId = eventId
                stopOrigin = origin
            }
        }
    }

    private fun normalizedDisplayGen(generation: Long): Long? = generation.takeIf { it > 0L }

    private fun buildFailureBlockedDecision(
        task: DispatchTaskSpec,
        currentDisplayGeneration: Long,
        frameworkStatusText: String? = null,
        extraEvidence: Map<String, String> = emptyMap(),
    ): DispatchDecision.BlockTask {
        val (seq, eventId) = nextEventMeta()
        val errCode = primaryErrorCode?.takeIf(String::isNotBlank) ?: RunErrorCode.FRAMEWORK_TASK_FAILED
        val causeId = primaryCauseEventId ?: eventId
        lockPrimaryFailure(
            errCode,
            causeId,
            stopOrigin.takeIf { it != StopOrigin.NONE && it != StopOrigin.USER_CANCEL } ?: StopOrigin.BUSINESS_FAILURE,
        )
        val outcome = TaskOutcomeWire(
            executionId = executionId,
            taskInstanceId = task.taskInstanceId,
            taskAttempt = 0,
            index = task.index,
            taskName = task.taskName,
            outcome = TaskOutcome.BLOCKED.name,
            success = false,
            cancelled = false,
            errorCode = errCode,
            causeEventId = causeId,
            eventId = eventId,
            sourceSeq = seq,
            frameworkStatus = frameworkStatusText,
            businessConfirmed = false,
            displayGeneration = normalizedDisplayGen(currentDisplayGeneration),
            stopOrigin = stopOrigin.name,
            message = failureStopReason?.takeIf(String::isNotBlank) ?: "blocked: $errCode",
            evidence = buildMap {
                put("primaryErrorCode", errCode)
                put("stopOrigin", stopOrigin.name)
                putAll(extraEvidence)
            },
        )
        settledOutcomes += outcome
        return DispatchDecision.BlockTask(outcome, needTouchCleanup = true)
    }

    /**
     * 派发任务前的门控检查。若显示代次漂移，先作废旧就绪证据并阻断依赖/业务任务。
     */
    fun evaluateBeforeDispatch(
        task: DispatchTaskSpec,
        currentDisplayGeneration: Long = activeFrozenDisplayGeneration,
    ): DispatchDecision {
        // 业务/配置硬拒收熔断优先于用户取消：零 PostTask、零触控直接标 BLOCKED 并延续首因错误码
        if (failureStopRequested.get()) {
            return buildFailureBlockedDecision(task, currentDisplayGeneration)
        }
        if (userStopRequested.get()) {
            return DispatchDecision.CancelRun
        }

        // 严格后台模式核验显示代次：代次缺失(<=0)或重建漂移均作废旧就绪态，绝不放行盲点
        val expectedFrozenGen = activeFrozenDisplayGeneration
        val displayInvalid = strictDisplayGeneration &&
            (expectedFrozenGen <= 0L || currentDisplayGeneration <= 0L || currentDisplayGeneration != expectedFrozenGen)
        if (displayInvalid) {
            worldReadyConfirmed = false
            worldReadyDisplayGeneration = null
            if (task.taskCategory != TaskCategory.SYSTEM_CLEANUP) {
                val (seq, eventId) = nextEventMeta()
                val errCode = if (expectedFrozenGen <= 0L || currentDisplayGeneration <= 0L) {
                    RunErrorCode.DISPLAY_NOT_READY
                } else {
                    RunErrorCode.DISPLAY_GENERATION_STALE
                }
                val causeId = primaryCauseEventId ?: eventId
                lockPrimaryFailure(errCode, causeId, StopOrigin.DISPLAY_INVALID)
                val outcome = TaskOutcomeWire(
                    executionId = executionId,
                    taskInstanceId = task.taskInstanceId,
                    taskAttempt = 0,
                    index = task.index,
                    taskName = task.taskName,
                    outcome = TaskOutcome.BLOCKED.name,
                    success = false,
                    cancelled = false,
                    errorCode = errCode,
                    causeEventId = causeId,
                    eventId = eventId,
                    sourceSeq = seq,
                    businessConfirmed = false,
                    displayGeneration = normalizedDisplayGen(currentDisplayGeneration),
                    stopOrigin = stopOrigin.name,
                    message = "blocked: $errCode",
                    evidence = buildMap {
                        put("frozenDisplayGeneration", expectedFrozenGen.toString())
                        put("currentDisplayGeneration", currentDisplayGeneration.toString())
                    },
                )
                settledOutcomes += outcome
                return DispatchDecision.BlockTask(outcome, needTouchCleanup = true)
            }
        }

        if (worldReadyConfirmed && worldReadyDisplayGeneration != currentDisplayGeneration) {
            // 非严格路径或前台重建导致代次变化时同样必须作废旧就绪态
            worldReadyConfirmed = false
            worldReadyDisplayGeneration = null
        }

        val blocksOnFailedWorld = task.requiresWorldReady ||
            PetitTaskDependencyRegistry.blocksOnWorldProviderFailure(task.taskName, task.entry)
        if (blocksOnFailedWorld && (worldProviderFailed || stopOrigin == StopOrigin.DISPLAY_INVALID)) {
            val (seq, eventId) = nextEventMeta()
            val causeId = primaryCauseEventId
            val outcome = TaskOutcomeWire(
                executionId = executionId,
                taskInstanceId = task.taskInstanceId,
                taskAttempt = 0,
                index = task.index,
                taskName = task.taskName,
                outcome = TaskOutcome.BLOCKED.name,
                success = false,
                cancelled = false,
                errorCode = RunErrorCode.DEPENDENCY_NOT_READY,
                causeEventId = causeId,
                eventId = eventId,
                sourceSeq = seq,
                businessConfirmed = false,
                displayGeneration = normalizedDisplayGen(currentDisplayGeneration),
                stopOrigin = stopOrigin.name,
                message = "blocked: ${RunErrorCode.DEPENDENCY_NOT_READY}",
                evidence = buildMap {
                    put("requiresWorldReady", task.requiresWorldReady.toString())
                    primaryErrorCode?.let { put("primaryErrorCode", it) }
                },
            )
            settledOutcomes += outcome
            return DispatchDecision.BlockTask(outcome, needTouchCleanup = false)
        }

        if (!task.requiresWorldReady) {
            return DispatchDecision.ExecuteTask
        }

        if (worldReadyConfirmed && worldReadyDisplayGeneration == currentDisplayGeneration) {
            return DispatchDecision.ExecuteTask
        }

        return DispatchDecision.RequireLiveWorldProbe
    }

    /**
     * 记录无启动任务计划的实时主世界就绪探针结果；返回 true 表示确认主世界就绪可放行，
     * 返回 false 表示未就绪，已锁定首因并产出一个 BLOCKED 任务结果（零业务触控）。
     */
    fun recordLiveWorldProbeResult(
        task: DispatchTaskSpec,
        probeTaskInstanceId: String,
        frameworkStatus: Int,
        receipt: AgentTaskResultWire?,
        currentDisplayGeneration: Long = activeFrozenDisplayGeneration,
    ): DispatchDecision {
        // AR-067：世界探针阻塞执行期间可能收到外部业务失败熔断或用户取消，返回后必须先复查停止位，严禁放行 ExecuteTask。
        if (failureStopRequested.get()) {
            worldReadyConfirmed = false
            worldReadyDisplayGeneration = null
            return buildFailureBlockedDecision(
                task = task,
                currentDisplayGeneration = currentDisplayGeneration,
                frameworkStatusText = statusText(frameworkStatus),
                extraEvidence = mapOf("probeTaskInstanceId" to probeTaskInstanceId),
            )
        }
        if (userStopRequested.get()) {
            worldReadyConfirmed = false
            worldReadyDisplayGeneration = null
            return DispatchDecision.CancelRun
        }

        val expectedFrozenGen = activeFrozenDisplayGeneration
        val displayInvalid = strictDisplayGeneration &&
            (expectedFrozenGen <= 0L || currentDisplayGeneration <= 0L || currentDisplayGeneration != expectedFrozenGen)
        if (displayInvalid) {
            worldReadyConfirmed = false
            worldReadyDisplayGeneration = null
            val (seq, eventId) = nextEventMeta()
            val errCode = if (expectedFrozenGen <= 0L || currentDisplayGeneration <= 0L) {
                RunErrorCode.DISPLAY_NOT_READY
            } else {
                RunErrorCode.DISPLAY_GENERATION_STALE
            }
            val causeId = primaryCauseEventId ?: eventId
            lockPrimaryFailure(errCode, causeId, StopOrigin.DISPLAY_INVALID)
            val outcome = TaskOutcomeWire(
                executionId = executionId,
                taskInstanceId = task.taskInstanceId,
                taskAttempt = 0,
                index = task.index,
                taskName = task.taskName,
                outcome = TaskOutcome.BLOCKED.name,
                success = false,
                cancelled = false,
                errorCode = errCode,
                causeEventId = causeId,
                eventId = eventId,
                sourceSeq = seq,
                frameworkStatus = statusText(frameworkStatus),
                businessConfirmed = false,
                displayGeneration = normalizedDisplayGen(currentDisplayGeneration),
                stopOrigin = stopOrigin.name,
                message = "blocked: $errCode",
                evidence = buildMap {
                    put("frozenDisplayGeneration", expectedFrozenGen.toString())
                    put("currentDisplayGeneration", currentDisplayGeneration.toString())
                    put("probeTaskInstanceId", probeTaskInstanceId)
                },
            )
            settledOutcomes += outcome
            return DispatchDecision.BlockTask(outcome, needTouchCleanup = true)
        }

        val validReceipt = validateReceipt(
            receipt = receipt,
            expectedTaskInstanceId = probeTaskInstanceId,
            expectedTaskAttempt = 1,
            expectedDisplayGeneration = currentDisplayGeneration,
        )
        val frameworkOk = frameworkStatus == MaaStatus.SUCCEEDED
        if (frameworkOk && validReceipt != null && validReceipt.success && validReceipt.worldReady) {
            worldReadyConfirmed = true
            worldReadyDisplayGeneration = currentDisplayGeneration
            return DispatchDecision.ExecuteTask
        }

        worldReadyConfirmed = false
        worldReadyDisplayGeneration = null
        worldProviderFailed = true

        val (probeSeq, probeEventId) = nextEventMeta()
        val probeError = when {
            validReceipt != null && !validReceipt.errorCode.isNullOrBlank() -> validReceipt.errorCode
            frameworkOk && validReceipt == null -> RunErrorCode.RESULT_MISSING
            !frameworkOk -> RunErrorCode.FRAMEWORK_TASK_FAILED
            else -> RunErrorCode.WORLD_NOT_READY
        }
        lockPrimaryFailure(probeError, probeEventId, StopOrigin.BUSINESS_FAILURE)

        val (blockSeq, blockEventId) = nextEventMeta()
        val outcome = TaskOutcomeWire(
            executionId = executionId,
            taskInstanceId = task.taskInstanceId,
            taskAttempt = 0,
            index = task.index,
            taskName = task.taskName,
            outcome = TaskOutcome.BLOCKED.name,
            success = false,
            cancelled = false,
            errorCode = RunErrorCode.DEPENDENCY_NOT_READY,
            causeEventId = primaryCauseEventId,
            eventId = blockEventId,
            sourceSeq = blockSeq,
            frameworkStatus = statusText(frameworkStatus),
            businessConfirmed = false,
            displayGeneration = normalizedDisplayGen(currentDisplayGeneration),
            lastStage = validReceipt?.lastStage,
            stopOrigin = stopOrigin.name,
            message = "blocked: live world probe failed ($probeError)",
            evidence = buildMap {
                put("probeEventId", probeEventId)
                put("probeSourceSeq", probeSeq.toString())
                put("probeErrorCode", probeError)
                put("framework", statusText(frameworkStatus))
                put("hudConfirmed", (validReceipt?.hudConfirmed == true).toString())
            },
        )
        settledOutcomes += outcome
        return DispatchDecision.BlockTask(outcome, needTouchCleanup = true)
    }

    /** 记录 PostTask 被框架拒绝的情况。 */
    fun settlePostTaskRejected(
        task: DispatchTaskSpec,
        currentDisplayGeneration: Long = activeFrozenDisplayGeneration,
    ): SettledTaskDecision {
        val (seq, eventId) = nextEventMeta()
        val userCancelled = userStopRequested.get() && primaryCauseEventId == null && !failureStopRequested.get()
        val outcomeEnum = if (userCancelled) TaskOutcome.CANCELLED else TaskOutcome.FAILED
        val errCode = when {
            userCancelled -> RunErrorCode.TASK_CANCELLED
            failureStopRequested.get() -> primaryErrorCode?.takeIf(String::isNotBlank) ?: RunErrorCode.POST_TASK_REJECTED
            else -> RunErrorCode.POST_TASK_REJECTED
        }
        if (task.providesWorldReady) {
            worldReadyConfirmed = false
            worldReadyDisplayGeneration = null
            worldProviderFailed = true
        }
        if (!userCancelled) {
            lockPrimaryFailure(errCode, eventId, StopOrigin.BUSINESS_FAILURE)
        }
        val wire = TaskOutcomeWire(
            executionId = executionId,
            taskInstanceId = task.taskInstanceId,
            taskAttempt = task.taskAttempt,
            index = task.index,
            taskName = task.taskName,
            outcome = outcomeEnum.name,
            success = false,
            cancelled = userCancelled,
            errorCode = errCode,
            causeEventId = if (userCancelled) null else primaryCauseEventId,
            eventId = eventId,
            sourceSeq = seq,
            frameworkStatus = "rejected",
            businessConfirmed = false,
            displayGeneration = normalizedDisplayGen(currentDisplayGeneration),
            stopOrigin = stopOrigin.name,
            message = "PostTask rejected",
        )
        settledOutcomes += wire
        return SettledTaskDecision(
            outcome = wire,
            needTouchCleanup = !userCancelled,
            haltRemainingTasks = userCancelled,
        )
    }

    /**
     * 校验一条回执是否归属当前 `(executionId, taskInstanceId, taskAttempt, displayGeneration)`，
     * 供 [SharedTaskQueueExecutor] 在快速探针与 L4 恢复阶段复用同一套防串台门槛。
     */
    fun isValidatedReceipt(
        receipt: AgentTaskResultWire?,
        expectedTaskInstanceId: String,
        expectedTaskAttempt: Int,
        expectedDisplayGeneration: Long,
    ): AgentTaskResultWire? = validateReceipt(
        receipt = receipt,
        expectedTaskInstanceId = expectedTaskInstanceId,
        expectedTaskAttempt = expectedTaskAttempt,
        expectedDisplayGeneration = expectedDisplayGeneration,
    )

    /**
     * 无副作用预判本次任务执行是否将以可恢复失败终结（排除成功与纯用户取消）。
     * 用于在正式写入 [settledOutcomes] 之前评估 L4 `RELAUNCH_AND_RESUME`，避免同索引重复回调被去重吞掉。
     */
    fun wouldSettleAsRecoverableFailure(
        task: DispatchTaskSpec,
        frameworkStatus: Int,
        receipt: AgentTaskResultWire?,
        currentDisplayGeneration: Long = activeFrozenDisplayGeneration,
    ): Boolean {
        val validReceipt = validateReceipt(
            receipt = receipt,
            expectedTaskInstanceId = task.taskInstanceId,
            expectedTaskAttempt = task.taskAttempt,
            expectedDisplayGeneration = currentDisplayGeneration,
        )
        val fwSucceeded = frameworkStatus == MaaStatus.SUCCEEDED
        val fwCancelled = frameworkStatus == MaaStatus.CANCELLED
        val pureUserCancel = userStopRequested.get() && primaryCauseEventId == null && !failureStopRequested.get()
        if (task.providesWorldReady) {
            if (fwSucceeded && validReceipt != null && validReceipt.success && validReceipt.worldReady) {
                return false
            }
            if (validReceipt != null &&
                validReceipt.outcome.equals(TaskOutcome.CANCELLED.name, ignoreCase = true) &&
                pureUserCancel
            ) {
                return false
            }
            return !(fwCancelled && pureUserCancel)
        }
        if (validReceipt != null && !validReceipt.success) {
            if (validReceipt.outcome.equals(TaskOutcome.CANCELLED.name, ignoreCase = true) && pureUserCancel) {
                return false
            }
            return true
        }
        if (!fwSucceeded) {
            return !(fwCancelled && pureUserCancel)
        }
        return false
    }

    /**
     * 阶段一主世界快速短路命中：目标游戏已在后台虚拟屏主世界就绪，
     * 直接记当前 `PetitStartApp` 为 [TaskOutcome.SUCCEEDED] 并确认本显示代次的主世界就绪证据。
     */
    fun settleStartAppFastPathHit(
        task: DispatchTaskSpec,
        probeReceipt: AgentTaskResultWire,
        currentDisplayGeneration: Long = activeFrozenDisplayGeneration,
        targetPackage: String? = null,
    ): SettledTaskDecision {
        val (seq, eventId) = nextEventMeta()
        synchronized(stateLock) {
            worldReadyConfirmed = true
            worldReadyDisplayGeneration = currentDisplayGeneration
            worldProviderFailed = false
        }
        val evidence = linkedMapOf(
            "fastPathSkippedStartApp" to "true",
            "skippedStartAppIntent" to "true",
            "worldReady" to "true",
            "hudConfirmed" to probeReceipt.hudConfirmed.toString(),
            "probeAction" to SharedTaskQueueExecutor.WORLD_PROBE_ENTRY,
        ).apply {
            targetPackage?.takeIf(String::isNotBlank)?.let { put("targetPackage", it) }
            probeReceipt.elapsedMs?.let { put("elapsedMs", it.toString()) }
            probeReceipt.lastStage?.takeIf(String::isNotBlank)?.let { put("lastStage", it) }
        }
        val wire = TaskOutcomeWire(
            executionId = executionId,
            taskInstanceId = task.taskInstanceId,
            taskAttempt = task.taskAttempt,
            index = task.index,
            taskName = task.taskName,
            outcome = TaskOutcome.SUCCEEDED.name,
            success = true,
            cancelled = false,
            errorCode = null,
            causeEventId = null,
            eventId = eventId,
            sourceSeq = seq,
            frameworkStatus = "FAST_SKIPPED",
            businessConfirmed = true,
            displayGeneration = normalizedDisplayGen(currentDisplayGeneration),
            lastStage = probeReceipt.lastStage,
            stopOrigin = stopOrigin.name,
            message = "world_ready_fast_skip",
            evidence = evidence,
        )
        settledOutcomes += wire
        return SettledTaskDecision(
            outcome = wire,
            needTouchCleanup = false,
            haltRemainingTasks = false,
        )
    }

    /**
     * L4 受控重启成功后准备恢复态：若重建了虚拟屏则切换到新显示代次，
     * 并清理仅归属本次待恢复故障的暂态 `failureStopRequested`；若用户已手动取消则绝不覆写。
     */
    fun prepareForL4Recovery(newDisplayGeneration: Long? = null) {
        synchronized(stateLock) {
            if (userStopRequested.get()) return
            if (newDisplayGeneration != null && newDisplayGeneration > 0L) {
                activeFrozenDisplayGeneration = newDisplayGeneration
            }
            failureStopRequested.set(false)
            failureStopReason = null
            val hasPriorSettledFailure = settledOutcomes.any {
                val o = TaskOutcome.fromWire(it.outcome)
                o == TaskOutcome.FAILED || o == TaskOutcome.RESULT_MISSING || o == TaskOutcome.BLOCKED
            }
            if (!hasPriorSettledFailure) {
                primaryErrorCode = null
                primaryCauseEventId = null
                stopOrigin = StopOrigin.NONE
                worldProviderFailed = false
            }
            worldReadyConfirmed = false
            worldReadyDisplayGeneration = null
        }
    }

    /** L4 受控重启后的 `PetitStartGame` 进服确认成功，同步登记主世界就绪态。 */
    fun confirmWorldReadyAfterL4Recovery(displayGeneration: Long) {
        synchronized(stateLock) {
            if (userStopRequested.get()) return
            worldReadyConfirmed = true
            worldReadyDisplayGeneration = displayGeneration
            worldProviderFailed = false
        }
    }

    /** 当 `providesWorldReady` 任务本身经 L4 重启 + `PetitStartGame(180s)` 进服确认成功时直接结算。 */
    fun settleL4RecoveredWorldProvider(
        task: DispatchTaskSpec,
        startGameReceipt: AgentTaskResultWire,
        currentDisplayGeneration: Long = activeFrozenDisplayGeneration,
        extraEvidence: Map<String, String> = emptyMap(),
    ): SettledTaskDecision {
        val (seq, eventId) = nextEventMeta()
        synchronized(stateLock) {
            worldReadyConfirmed = true
            worldReadyDisplayGeneration = currentDisplayGeneration
            worldProviderFailed = false
        }
        val evidence = linkedMapOf(
            "framework" to "SUCCEEDED",
            "worldReady" to "true",
            "hudConfirmed" to startGameReceipt.hudConfirmed.toString(),
        ).apply {
            startGameReceipt.elapsedMs?.let { put("elapsedMs", it.toString()) }
            startGameReceipt.lastStage?.takeIf(String::isNotBlank)?.let { put("lastStage", it) }
            putAll(extraEvidence)
        }
        val wire = TaskOutcomeWire(
            executionId = executionId,
            taskInstanceId = task.taskInstanceId,
            taskAttempt = task.taskAttempt,
            index = task.index,
            taskName = task.taskName,
            outcome = TaskOutcome.SUCCEEDED.name,
            success = true,
            cancelled = false,
            errorCode = null,
            causeEventId = null,
            eventId = eventId,
            sourceSeq = seq,
            frameworkStatus = "SUCCEEDED",
            businessConfirmed = true,
            displayGeneration = normalizedDisplayGen(currentDisplayGeneration),
            lastStage = startGameReceipt.lastStage,
            stopOrigin = stopOrigin.name,
            message = "l4_relaunch_world_ready",
            evidence = evidence,
        )
        settledOutcomes += wire
        return SettledTaskDecision(
            outcome = wire,
            needTouchCleanup = false,
            haltRemainingTasks = false,
        )
    }

    /** L4 重启或进服恢复失败（含遇到登录/协议敏感页）立即止损结算并强制中止剩余队列。 */
    fun settleL4RecoveryFailed(
        task: DispatchTaskSpec,
        errorCode: String,
        message: String,
        currentDisplayGeneration: Long = activeFrozenDisplayGeneration,
        extraEvidence: Map<String, String> = emptyMap(),
    ): SettledTaskDecision {
        val (seq, eventId) = nextEventMeta()
        val normalizedCode = errorCode.trim().ifBlank { RunErrorCode.RELAUNCH_RECOVERY_FAILED }
        synchronized(stateLock) {
            worldReadyConfirmed = false
            worldReadyDisplayGeneration = null
            worldProviderFailed = true
        }
        lockPrimaryFailure(normalizedCode, eventId, StopOrigin.BUSINESS_FAILURE)
        val evidence = linkedMapOf<String, String>().apply {
            putAll(extraEvidence)
            if (cleanupErrors.isNotEmpty()) {
                put("cleanupErrors", cleanupErrors.joinToString("; "))
            }
        }
        val wire = TaskOutcomeWire(
            executionId = executionId,
            taskInstanceId = task.taskInstanceId,
            taskAttempt = task.taskAttempt,
            index = task.index,
            taskName = task.taskName,
            outcome = TaskOutcome.FAILED.name,
            success = false,
            cancelled = false,
            errorCode = normalizedCode,
            causeEventId = primaryCauseEventId ?: eventId,
            eventId = eventId,
            sourceSeq = seq,
            frameworkStatus = "FAILED",
            businessConfirmed = false,
            displayGeneration = normalizedDisplayGen(currentDisplayGeneration),
            stopOrigin = stopOrigin.name,
            message = message.ifBlank { normalizedCode },
            evidence = evidence,
        )
        settledOutcomes += wire
        return SettledTaskDecision(
            outcome = wire,
            needTouchCleanup = true,
            haltRemainingTasks = true,
        )
    }

    /**
     * 权威任务结算：结合外层框架状态、C++ Agent 结构化业务回执与停止来源，
     * 覆盖 H.2.1 全部四象限组合与缺回执 `RESULT_MISSING`。
     */
    fun settleExecutedTask(
        task: DispatchTaskSpec,
        frameworkStatus: Int,
        receipt: AgentTaskResultWire?,
        currentDisplayGeneration: Long = activeFrozenDisplayGeneration,
        extraEvidence: Map<String, String> = emptyMap(),
        fallbackErrorCode: String? = null,
    ): SettledTaskDecision {
        val (seq, eventId) = nextEventMeta()
        val fwText = statusText(frameworkStatus)
        val fwSucceeded = frameworkStatus == MaaStatus.SUCCEEDED
        val fwCancelled = frameworkStatus == MaaStatus.CANCELLED
        val validReceipt = validateReceipt(
            receipt = receipt,
            expectedTaskInstanceId = task.taskInstanceId,
            expectedTaskAttempt = task.taskAttempt,
            expectedDisplayGeneration = currentDisplayGeneration,
        )
        val staleReceiptIgnored = receipt != null && validReceipt == null
        val userCancelledNow = userStopRequested.get()

        val evidence = linkedMapOf<String, String>()
        evidence["framework"] = fwText
        if (staleReceiptIgnored) {
            evidence["staleReceiptIgnored"] = "true"
        }
        if (validReceipt != null) {
            validReceipt.action.takeIf(String::isNotBlank)?.let { evidence["action"] = it }
            if (task.providesWorldReady || validReceipt.worldReady || validReceipt.hudConfirmed) {
                evidence["hudConfirmed"] = validReceipt.hudConfirmed.toString()
                evidence["worldReady"] = validReceipt.worldReady.toString()
            }
            validReceipt.elapsedMs?.let { evidence["elapsedMs"] = it.toString() }
            validReceipt.lastStage?.takeIf(String::isNotBlank)?.let { evidence["lastStage"] = it }
            validReceipt.domain?.takeIf(String::isNotBlank)?.let { evidence["domain"] = it }
            validReceipt.maturity?.takeIf(String::isNotBlank)?.let { evidence["maturity"] = it }
            validReceipt.detail?.takeIf(String::isNotBlank)?.let { evidence["detail"] = it }
            validReceipt.repeatCount?.takeIf { it > 1 }?.let { evidence["repeat_count"] = it.toString() }
            validReceipt.requestedEp?.takeIf(String::isNotBlank)?.let { evidence["requested_ep"] = it }
            validReceipt.actualEp?.takeIf(String::isNotBlank)?.let { evidence["actual_ep"] = it }
            if (validReceipt.stopRequested) evidence["agentPostStop"] = "true"
        }

        val finalOutcome: TaskOutcome
        val errorCode: String?
        val businessConfirmed: Boolean?
        var needTouchCleanup = false
        var haltAll = false

        if (task.providesWorldReady) {
            when {
                // 象限 1：框架成功 + 业务回执明确确认主世界就绪
                fwSucceeded && validReceipt != null && validReceipt.success && validReceipt.worldReady -> {
                    finalOutcome = TaskOutcome.SUCCEEDED
                    errorCode = null
                    businessConfirmed = true
                    worldReadyConfirmed = true
                    worldReadyDisplayGeneration = currentDisplayGeneration
                    // 后续恢复链（如「关闭游戏 → 启动游戏」）重新确认主世界就绪后，解除先前失灵阻断标记，
                    // 但仍保留 primaryErrorCode/primaryCauseEventId 以保证整轮汇总诚实记为 COMPLETED_WITH_FAILURES。
                    worldProviderFailed = false
                }

                // 象限 2：业务回执明确失败或未确认主世界（含外层 SUCCEEDED 但 HUD 300s 超时的 HBN 场景）
                validReceipt != null && (!validReceipt.success || !validReceipt.worldReady) -> {
                    val receiptCancelledByUser =
                        validReceipt.outcome.equals(TaskOutcome.CANCELLED.name, ignoreCase = true) &&
                            userCancelledNow &&
                            primaryCauseEventId == null
                    worldReadyConfirmed = false
                    worldReadyDisplayGeneration = null
                    worldProviderFailed = true
                    businessConfirmed = false
                    if (receiptCancelledByUser) {
                        finalOutcome = TaskOutcome.CANCELLED
                        errorCode = RunErrorCode.TASK_CANCELLED
                        stopOrigin = StopOrigin.USER_CANCEL
                        haltAll = true
                    } else {
                        finalOutcome = TaskOutcome.FAILED
                        val receiptCode = validReceipt.errorCode?.takeIf(String::isNotBlank)
                        errorCode = if (failureStopRequested.get() &&
                            !primaryErrorCode.isNullOrBlank() &&
                            (receiptCode == null || receiptCode == RunErrorCode.TASK_CANCELLED)
                        ) {
                            primaryErrorCode
                        } else {
                            receiptCode ?: RunErrorCode.WORLD_HUD_TIMEOUT
                        }
                        // 业务失败引起的 PostStop 绝不改记为用户取消；即使后到 userStop 也锁定首因
                        lockPrimaryFailure(errorCode!!, eventId, StopOrigin.BUSINESS_FAILURE)
                    }
                    needTouchCleanup = true
                }

                // 象限 3：业务回执称成功，但外层框架未成功（v6.0 用户取消回 CANCELLED 时按取消处理，其余记框架失败且不放行依赖任务）
                !fwSucceeded && validReceipt != null && validReceipt.success -> {
                    worldReadyConfirmed = false
                    worldReadyDisplayGeneration = null
                    worldProviderFailed = true
                    businessConfirmed = true
                    evidence["businessConfirmed"] = "true"
                    if (fwCancelled && userCancelledNow && primaryCauseEventId == null && !failureStopRequested.get()) {
                        finalOutcome = TaskOutcome.CANCELLED
                        errorCode = RunErrorCode.TASK_CANCELLED
                        stopOrigin = StopOrigin.USER_CANCEL
                        haltAll = true
                    } else {
                        finalOutcome = TaskOutcome.FAILED
                        errorCode = RunErrorCode.FRAMEWORK_TASK_FAILED
                        lockPrimaryFailure(errorCode, eventId, StopOrigin.BUSINESS_FAILURE)
                    }
                    needTouchCleanup = true
                }

                // 象限 4a：外层框架 SUCCEEDED 但必需的业务回执缺失（或仅收到过期代次回执）-> RESULT_MISSING
                fwSucceeded -> {
                    worldReadyConfirmed = false
                    worldReadyDisplayGeneration = null
                    worldProviderFailed = true
                    businessConfirmed = false
                    finalOutcome = TaskOutcome.RESULT_MISSING
                    errorCode = RunErrorCode.RESULT_MISSING
                    lockPrimaryFailure(errorCode, eventId, StopOrigin.BUSINESS_FAILURE)
                    needTouchCleanup = true
                }

                // 象限 4b：外层框架直接未成功且无回执（v6.0 仅 CANCELLED + 用户主动叫停记取消，真实 FAILED 仍记失败）
                else -> {
                    worldReadyConfirmed = false
                    worldReadyDisplayGeneration = null
                    worldProviderFailed = true
                    businessConfirmed = false
                    if (fwCancelled && userCancelledNow && primaryCauseEventId == null && !failureStopRequested.get()) {
                        finalOutcome = TaskOutcome.CANCELLED
                        errorCode = RunErrorCode.TASK_CANCELLED
                        stopOrigin = StopOrigin.USER_CANCEL
                        haltAll = true
                    } else {
                        finalOutcome = TaskOutcome.FAILED
                        val fallbackCode = fallbackErrorCode?.takeIf(String::isNotBlank)
                            ?: RunErrorCode.FRAMEWORK_TASK_FAILED
                        errorCode = if (failureStopRequested.get()) {
                            primaryErrorCode?.takeIf(String::isNotBlank) ?: fallbackCode
                        } else {
                            fallbackCode
                        }
                        lockPrimaryFailure(errorCode, eventId, StopOrigin.BUSINESS_FAILURE)
                    }
                    needTouchCleanup = true
                }
            }
        } else {
            // 非进游提供者任务（普通业务 / 诊断 / 清理）
            when {
                validReceipt != null && !validReceipt.success -> {
                    val receiptCancelledByUser =
                        validReceipt.outcome.equals(TaskOutcome.CANCELLED.name, ignoreCase = true) &&
                            userCancelledNow &&
                            primaryCauseEventId == null
                    businessConfirmed = false
                    if (receiptCancelledByUser) {
                        finalOutcome = TaskOutcome.CANCELLED
                        errorCode = RunErrorCode.TASK_CANCELLED
                        stopOrigin = StopOrigin.USER_CANCEL
                        haltAll = true
                    } else {
                        finalOutcome = TaskOutcome.FAILED
                        val receiptCode = validReceipt.errorCode?.takeIf(String::isNotBlank)
                        errorCode = if (failureStopRequested.get() &&
                            !primaryErrorCode.isNullOrBlank() &&
                            (receiptCode == null || receiptCode == RunErrorCode.TASK_CANCELLED)
                        ) {
                            primaryErrorCode
                        } else {
                            receiptCode ?: RunErrorCode.FRAMEWORK_TASK_FAILED
                        }
                        lockPrimaryFailure(errorCode!!, eventId, StopOrigin.BUSINESS_FAILURE)
                    }
                    needTouchCleanup = true
                }

                !fwSucceeded -> {
                    businessConfirmed = validReceipt?.success
                    if (fwCancelled && userCancelledNow && primaryCauseEventId == null && !failureStopRequested.get()) {
                        finalOutcome = TaskOutcome.CANCELLED
                        errorCode = RunErrorCode.TASK_CANCELLED
                        stopOrigin = StopOrigin.USER_CANCEL
                        haltAll = true
                    } else {
                        finalOutcome = TaskOutcome.FAILED
                        val fallbackCode = fallbackErrorCode?.takeIf(String::isNotBlank)
                            ?: RunErrorCode.FRAMEWORK_TASK_FAILED
                        errorCode = if (failureStopRequested.get()) {
                            primaryErrorCode?.takeIf(String::isNotBlank) ?: fallbackCode
                        } else {
                            fallbackCode
                        }
                        lockPrimaryFailure(errorCode, eventId, StopOrigin.BUSINESS_FAILURE)
                    }
                    needTouchCleanup = true
                }

                else -> {
                    finalOutcome = TaskOutcome.SUCCEEDED
                    errorCode = null
                    businessConfirmed = validReceipt?.success ?: true
                    val receiptWarnCode = validReceipt?.errorCode?.takeIf(String::isNotBlank)
                    if (receiptWarnCode != null && ObservabilityErrorCode.isDegradableOnly(receiptWarnCode)) {
                        evidence["degradedErrorCode"] = receiptWarnCode
                    }
                }
            }
        }

        if (extraEvidence.isNotEmpty()) {
            evidence.putAll(extraEvidence)
        }
        if (cleanupErrors.isNotEmpty()) {
            evidence["cleanupErrors"] = cleanupErrors.joinToString("; ")
        }

        val isCancelled = finalOutcome == TaskOutcome.CANCELLED
        val wire = TaskOutcomeWire(
            executionId = executionId,
            taskInstanceId = task.taskInstanceId,
            taskAttempt = task.taskAttempt,
            index = task.index,
            taskName = task.taskName,
            outcome = finalOutcome.name,
            success = finalOutcome.isSuccess,
            cancelled = isCancelled,
            errorCode = errorCode,
            causeEventId = if (finalOutcome.isSuccess || isCancelled) null else (primaryCauseEventId ?: eventId),
            eventId = eventId,
            sourceSeq = seq,
            frameworkStatus = fwText,
            businessConfirmed = businessConfirmed,
            displayGeneration = normalizedDisplayGen(currentDisplayGeneration),
            lastStage = validReceipt?.lastStage,
            stopOrigin = stopOrigin.name,
            message = validReceipt?.detail?.takeIf(String::isNotBlank)
                ?: validReceipt?.message?.takeIf(String::isNotBlank)
                ?: failureStopReason?.takeIf { !finalOutcome.isSuccess && !isCancelled && failureStopRequested.get() && it.isNotBlank() }
                ?: errorCode
                ?: fwText,
            evidence = evidence,
        )
        settledOutcomes += wire
        return SettledTaskDecision(
            outcome = wire,
            needTouchCleanup = needTouchCleanup,
            haltRemainingTasks = haltAll,
        )
    }

    /**
     * 汇总整轮权威结局：若已存在业务失败/缺回执/阻断首因，即使后续收到用户停止或 Agent 触发过 PostStop，
     * 整轮仍以 [RunOutcome.COMPLETED_WITH_FAILURES] 收口，绝不改记为 CANCELLED。
     */
    fun buildRunSummary(
        fatalOutcome: Int? = null,
        fatalReason: String = "",
        currentDisplayGeneration: Long = activeFrozenDisplayGeneration,
    ): RunSummaryWire {
        val hasFailureOrBlock = settledOutcomes.any {
            val o = TaskOutcome.fromWire(it.outcome)
            o == TaskOutcome.FAILED || o == TaskOutcome.RESULT_MISSING || o == TaskOutcome.BLOCKED
        }
        val anyCancelled = settledOutcomes.any {
            TaskOutcome.fromWire(it.outcome) == TaskOutcome.CANCELLED
        }
        val runOutcome = when {
            fatalOutcome != null -> fatalOutcome
            hasFailureOrBlock || failureStopRequested.get() -> RunOutcome.COMPLETED_WITH_FAILURES
            userStopRequested.get() || anyCancelled -> RunOutcome.CANCELLED
            else -> RunOutcome.COMPLETED
        }
        val finalStopOrigin = when {
            primaryCauseEventId != null && stopOrigin != StopOrigin.NONE -> stopOrigin
            runOutcome == RunOutcome.CANCELLED -> StopOrigin.USER_CANCEL
            else -> stopOrigin
        }
        val reasonText = fatalReason.ifBlank { primaryErrorCode.orEmpty() }
        return RunSummaryWire(
            executionId = executionId,
            runOutcome = runOutcome,
            reason = reasonText,
            stopOrigin = finalStopOrigin.name,
            primaryErrorCode = primaryErrorCode,
            primaryCauseEventId = primaryCauseEventId,
            displayGeneration = normalizedDisplayGen(currentDisplayGeneration),
            taskOutcomes = settledOutcomes.toList(),
        )
    }

    private fun validateReceipt(
        receipt: AgentTaskResultWire?,
        expectedTaskInstanceId: String,
        expectedTaskAttempt: Int,
        expectedDisplayGeneration: Long,
    ): AgentTaskResultWire? {
        if (receipt == null) return null
        if (receipt.executionId != executionId) return null
        if (receipt.taskInstanceId != expectedTaskInstanceId) return null
        if (receipt.taskAttempt != expectedTaskAttempt) return null
        if (expectedDisplayGeneration > 0L && receipt.displayGeneration != expectedDisplayGeneration) {
            return null
        }
        return receipt
    }

    companion object {
        fun statusText(status: Int): String = when (status) {
            MaaStatus.SUCCEEDED -> "SUCCEEDED"
            MaaStatus.FAILED -> "FAILED"
            MaaStatus.CANCELLED -> "CANCELLED"
            MaaStatus.RUNNING -> "RUNNING"
            MaaStatus.PENDING -> "PENDING"
            else -> "INVALID($status)"
        }
    }
}

