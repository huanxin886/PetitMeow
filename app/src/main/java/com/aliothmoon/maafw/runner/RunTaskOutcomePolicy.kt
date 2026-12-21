package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.maa.MaaStatus
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import java.io.File
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

/**
 * 任务依赖声明表：将 PetitMeow 28 项任务明确分为进游提供者、主世界业务任务、诊断与纯系统清理，
 * 避免一刀切阻断，同时对未知的非 PetitMeow PI 测试任务保持默认不阻断以维持壳层兼容。
 */
object PetitTaskDependencyRegistry {

    data class TaskDependency(
        val providesWorldReady: Boolean,
        val requiresWorldReady: Boolean,
        val category: TaskCategory,
    )

    private val WORLD_PROVIDER_TASKS = setOf(
        "PetitStartApp",
        "PetitStartGame",
    )

    private val SYSTEM_CLEANUP_TASKS = setOf(
        "PetitStopApp",
    )

    private val DIAGNOSTIC_TASKS = setOf(
        "PetitInspectUI",
        "PetitNoOp",
    )

    private val WORLD_DEPENDENT_TASKS = setOf(
        "PetitClaimMail",
        "PetitClaimEvents",
        "PetitClaimFootprints",
        "PetitClaimEncyclopedia",
        "PetitClaimBazaarDaily",
        "PetitRedeemCodes",
        "PetitOpenMeteors",
        "PetitNpcChat",
        "PetitFixedFishing",
        "PetitCoastalFishing",
        "PetitRiverFishing",
        "PetitInlandLakeFishing",
        "PetitBazaarBridgeFishing",
        "PetitCoastalPickup",
        "PetitExplorationAssist",
        // 注：PetitAutoCooking 在灶台烹饪界面直接启动（无主世界 HUD），不列入主世界强依赖，
        // 避免与实时主世界探针形成「回主界面无烹饪界面、回烹饪无主界面」死锁；
        // 任务内部 Preflight 已自带烹饪界面按钮/弹窗与网络断线守卫。
        "PetitAutoPickup",
        "PetitAutoBugCatch",
        "PetitAutoTongs",
        "PetitAutoRhythm",
        "PetitAutoReel",
        "PetitAutoEat",
        "PetitAutoDialogue",
        "PetitAutoNavigate",
        "PetitIslandMapInit",
        "PetitIslandMapUpdate",
        "PetitAutoWoodcutting",
        "PetitAutoFlowerPicking",
    )

    /**
     * 允许在无常规主世界 HUD 画面下直接启动的自检型业务任务（如灶台烹饪界面、鱼塘贴边隐藏 HUD 的原地脱困）：
     * 单独启动时跳过实时主世界 HUD 探针防死锁，但当前序进游或探针已明确失败（worldProviderFailed）时仍须级联阻断。
     */
    private val SELF_PREFLIGHT_BUSINESS_TASKS = setOf(
        "PetitAutoCooking",
        "PetitAutoRecovery",
    )

    fun blocksOnWorldProviderFailure(taskName: String, entry: String = taskName): Boolean {
        val key = taskName.ifBlank { entry }
        return key in WORLD_DEPENDENT_TASKS ||
            entry in WORLD_DEPENDENT_TASKS ||
            key in SELF_PREFLIGHT_BUSINESS_TASKS ||
            entry in SELF_PREFLIGHT_BUSINESS_TASKS
    }

    fun resolve(taskName: String, entry: String = taskName): TaskDependency {
        val key = taskName.ifBlank { entry }
        return when {
            key in WORLD_PROVIDER_TASKS || entry in WORLD_PROVIDER_TASKS ->
                TaskDependency(
                    providesWorldReady = true,
                    requiresWorldReady = false,
                    category = TaskCategory.WORLD_PROVIDER,
                )

            key in SYSTEM_CLEANUP_TASKS || entry in SYSTEM_CLEANUP_TASKS ->
                TaskDependency(
                    providesWorldReady = false,
                    requiresWorldReady = false,
                    category = TaskCategory.SYSTEM_CLEANUP,
                )

            key in DIAGNOSTIC_TASKS || entry in DIAGNOSTIC_TASKS ->
                TaskDependency(
                    providesWorldReady = false,
                    requiresWorldReady = false,
                    category = TaskCategory.DIAGNOSTIC,
                )

            key in WORLD_DEPENDENT_TASKS || entry in WORLD_DEPENDENT_TASKS ->
                TaskDependency(
                    providesWorldReady = false,
                    requiresWorldReady = true,
                    category = TaskCategory.BUSINESS,
                )

            else ->
                TaskDependency(
                    providesWorldReady = false,
                    requiresWorldReady = false,
                    category = TaskCategory.BUSINESS,
                )
        }
    }
}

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
        currentDisplayGeneration: Long = frozenDisplayGeneration,
    ): DispatchDecision {
        // 业务/配置硬拒收熔断优先于用户取消：零 PostTask、零触控直接标 BLOCKED 并延续首因错误码
        if (failureStopRequested.get()) {
            return buildFailureBlockedDecision(task, currentDisplayGeneration)
        }
        if (userStopRequested.get()) {
            return DispatchDecision.CancelRun
        }

        // 严格后台模式核验显示代次：代次缺失(<=0)或重建漂移均作废旧就绪态，绝不放行盲点
        val displayInvalid = strictDisplayGeneration &&
            (frozenDisplayGeneration <= 0L || currentDisplayGeneration <= 0L || currentDisplayGeneration != frozenDisplayGeneration)
        if (displayInvalid) {
            worldReadyConfirmed = false
            worldReadyDisplayGeneration = null
            if (task.taskCategory != TaskCategory.SYSTEM_CLEANUP) {
                val (seq, eventId) = nextEventMeta()
                val errCode = if (frozenDisplayGeneration <= 0L || currentDisplayGeneration <= 0L) {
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
                        put("frozenDisplayGeneration", frozenDisplayGeneration.toString())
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
        currentDisplayGeneration: Long = frozenDisplayGeneration,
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

        val displayInvalid = strictDisplayGeneration &&
            (frozenDisplayGeneration <= 0L || currentDisplayGeneration <= 0L || currentDisplayGeneration != frozenDisplayGeneration)
        if (displayInvalid) {
            worldReadyConfirmed = false
            worldReadyDisplayGeneration = null
            val (seq, eventId) = nextEventMeta()
            val errCode = if (frozenDisplayGeneration <= 0L || currentDisplayGeneration <= 0L) {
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
                    put("frozenDisplayGeneration", frozenDisplayGeneration.toString())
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
        currentDisplayGeneration: Long = frozenDisplayGeneration,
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
     * 权威任务结算：结合外层框架状态、C++ Agent 结构化业务回执与停止来源，
     * 覆盖 H.2.1 全部四象限组合与缺回执 `RESULT_MISSING`。
     */
    fun settleExecutedTask(
        task: DispatchTaskSpec,
        frameworkStatus: Int,
        receipt: AgentTaskResultWire?,
        currentDisplayGeneration: Long = frozenDisplayGeneration,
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
                        errorCode = validReceipt.errorCode?.takeIf(String::isNotBlank)
                            ?: RunErrorCode.WORLD_HUD_TIMEOUT
                        // 业务失败引起的 PostStop 绝不改记为用户取消；即使后到 userStop 也锁定首因
                        lockPrimaryFailure(errorCode, eventId, StopOrigin.BUSINESS_FAILURE)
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
                        errorCode = if (failureStopRequested.get()) {
                            primaryErrorCode?.takeIf(String::isNotBlank) ?: RunErrorCode.FRAMEWORK_TASK_FAILED
                        } else {
                            RunErrorCode.FRAMEWORK_TASK_FAILED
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
                        errorCode = validReceipt.errorCode?.takeIf(String::isNotBlank)
                            ?: RunErrorCode.FRAMEWORK_TASK_FAILED
                        lockPrimaryFailure(errorCode, eventId, StopOrigin.BUSINESS_FAILURE)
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
                        errorCode = if (failureStopRequested.get()) {
                            primaryErrorCode?.takeIf(String::isNotBlank) ?: RunErrorCode.FRAMEWORK_TASK_FAILED
                        } else {
                            RunErrorCode.FRAMEWORK_TASK_FAILED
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
        currentDisplayGeneration: Long = frozenDisplayGeneration,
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

/**
 * Runner 与 C++ Agent 之间的结构化业务结果通道。
 *
 * 主通道：写入 `PETIT_RESULT_DIR/active_task.json` -> Agent 在返回 MaaBool 前原子落盘 `<resultFile>`，
 * 具备天然 happens-before 顺序保证，无需静默 sleep 或解析人类日志。
 * 兜底通道：磁盘不可写时，由 Runner 的直接输出泵截获 `@@PETIT:TASK_RESULT@@ <json>`（绝不经过 DROP_OLDEST 流），
 * 并通过受限 CountDownLatch（<= 150ms）立即唤醒读取。
 */
class AgentResultChannel(
    private val resultDir: File,
) {
    private data class ResultKey(
        val executionId: String,
        val taskInstanceId: String,
        val taskAttempt: Int,
    )

    private data class ActiveScope(
        val descriptor: ActiveTaskDescriptorWire,
        val allowUnscopedBinding: Boolean,
    )

    private val memoryReceipts = ConcurrentHashMap<ResultKey, AgentTaskResultWire>()
    private val waiters = ConcurrentHashMap<ResultKey, CountDownLatch>()
    private val activeTaskLock = Any()
    private var activeScope: ActiveScope? = null
    private val completedActionsByExecution = LinkedHashMap<String, MutableSet<String>>()

    fun directoryPath(): String = resultDir.absolutePath

    fun ensureReadyAndPrune() {
        runCatching {
            if (!resultDir.isDirectory) resultDir.mkdirs()
            val files = resultDir.listFiles()
                ?.filter {
                    it.isFile &&
                        it.name.endsWith(".json") &&
                        it.name != ACTIVE_TASK_FILE &&
                        it.name != STOP_SIGNAL_FILE
                }
                ?.sortedByDescending { it.lastModified() }
                .orEmpty()
            if (files.size > MAX_RETAINED_RESULT_FILES) {
                files.drop(MAX_RETAINED_RESULT_FILES).forEach { runCatching { it.delete() } }
            }
        }
    }

    /** 投递单任务前写入原子 active_task.json 并清除同名旧回执。 */
    fun prepareForTask(
        executionId: String,
        taskInstanceId: String,
        taskAttempt: Int,
        displayGeneration: Long,
        taskName: String,
        entry: String,
    ): File? {
        val key = ResultKey(executionId, taskInstanceId, taskAttempt)
        memoryReceipts.remove(key)
        waiters[key] = CountDownLatch(1)

        val fileName = safeResultFileName(executionId, taskInstanceId, taskAttempt)
        val resultFile = resolveSafeChild(fileName) ?: return null
        runCatching { if (resultFile.exists()) resultFile.delete() }
        clearStopSignal()

        val descriptor = ActiveTaskDescriptorWire(
            executionId = executionId,
            taskInstanceId = taskInstanceId,
            taskAttempt = taskAttempt,
            displayGeneration = displayGeneration,
            taskName = taskName,
            entry = entry,
            resultFile = fileName,
        )
        synchronized(activeTaskLock) {
            activeScope?.descriptor?.let { prev ->
                recordCompletedActionLocked(prev)
            }
            val completedInExec = completedActionsByExecution[executionId].orEmpty()
            val normEntry = entry.trim().lowercase()
            val normName = taskName.trim().lowercase()
            val seenBefore = (normEntry.isNotEmpty() && normEntry in completedInExec) ||
                (normName.isNotEmpty() && normName in completedInExec)
            activeScope = ActiveScope(
                descriptor = descriptor,
                allowUnscopedBinding = !seenBefore,
            )
        }
        runCatching {
            if (!resultDir.isDirectory) resultDir.mkdirs()
            val target = resolveSafeChild(ACTIVE_TASK_FILE) ?: return resultFile
            val tmp = File(resultDir, "$ACTIVE_TASK_FILE.tmp.${System.nanoTime()}")
            tmp.writeText(runPlanWireJson.encodeToString(descriptor), Charsets.UTF_8)
            if (!tmp.renameTo(target)) {
                target.writeText(tmp.readText(Charsets.UTF_8), Charsets.UTF_8)
                tmp.delete()
            }
        }
        return resultFile
    }

    /** 在 MaaTaskerPostStop 前原子落盘停止来源，避免 Agent 将守护熔断/业务失败误报为用户取消。 */
    fun writeStopSignal(
        executionId: String,
        stopOrigin: String,
        errorCode: String,
        reason: String = "",
    ) {
        val signal = StopSignalWire(
            executionId = executionId,
            stopOrigin = stopOrigin,
            errorCode = errorCode,
            reason = reason,
        )
        runCatching {
            if (!resultDir.isDirectory) resultDir.mkdirs()
            val target = resolveSafeChild(STOP_SIGNAL_FILE) ?: return
            val tmp = File(resultDir, "$STOP_SIGNAL_FILE.tmp.${System.nanoTime()}")
            tmp.writeText(runPlanWireJson.encodeToString(signal), Charsets.UTF_8)
            if (!tmp.renameTo(target)) {
                target.writeText(tmp.readText(Charsets.UTF_8), Charsets.UTF_8)
                tmp.delete()
            }
        }
    }

    /** 清理本轮停止归因文件，防止跨任务/跨轮次残留。 */
    fun clearStopSignal() {
        runCatching {
            val target = resolveSafeChild(STOP_SIGNAL_FILE) ?: return
            if (target.exists()) target.delete()
        }
    }

    /** 由 Agent stdout 泵线程直接调用，拦截全任务结构化回执行并执行幂等去重（绝不经 DROP_OLDEST _events）。 */
    fun onDirectAgentOutput(chunk: String) {
        if (!chunk.contains(TASK_RESULT_PREFIX)) return
        chunk.lineSequence().forEach { rawLine ->
            val trimmed = rawLine.trim()
            if (!trimmed.startsWith(TASK_RESULT_PREFIX)) return@forEach
            val payload = trimmed.removePrefix(TASK_RESULT_PREFIX).trim()
            if (payload.isEmpty()) return@forEach
            val parsed = AgentTaskResultParser.parseJson(payload) ?: return@forEach
            val (bound, expectedGen) = synchronized(activeTaskLock) {
                val scope = activeScope
                val resolved = AgentTaskResultParser.bindToActiveTask(
                    parsed = parsed,
                    activeTask = scope?.descriptor,
                    allowUnscopedBinding = scope?.allowUnscopedBinding ?: false,
                ) ?: return@synchronized (null to 0L)
                val gen = scope?.descriptor?.takeIf {
                    it.executionId == resolved.executionId &&
                        it.taskInstanceId == resolved.taskInstanceId &&
                        it.taskAttempt == resolved.taskAttempt
                }?.displayGeneration ?: 0L
                resolved to gen
            }
            if (bound == null) return@forEach
            val key = ResultKey(bound.executionId, bound.taskInstanceId, bound.taskAttempt)
            if (expectedGen > 0L && bound.displayGeneration != expectedGen) {
                return@forEach
            }
            memoryReceipts.compute(key) { _, prev ->
                AgentTaskResultParser.chooseMoreSpecificReceipt(prev, bound)
            }
            waiters[key]?.countDown()
        }
    }

    /**
     * MaaTaskerWait 返回后同步查询结果：
     * 1. 读取原子落盘结果文件与内存直通回执，先严格按 `(executionId, taskInstanceId, taskAttempt, displayGeneration)`
     *    过滤错作用域/过期候选，再按语义优先级与具体度幂等合并（优先保留细粒度硬失败）；
     * 2. 若仍缺失且 [awaitIfMissing] 为真，在受限 [maxWaitMs] 内等待回执到达。
     */
    fun readReceipt(
        executionId: String,
        taskInstanceId: String,
        taskAttempt: Int,
        resultFile: File?,
        awaitIfMissing: Boolean,
        maxWaitMs: Long = DEFAULT_RECEIPT_WAIT_MS,
        expectedDisplayGeneration: Long = 0L,
    ): AgentTaskResultWire? {
        val key = ResultKey(executionId, taskInstanceId, taskAttempt)
        val scope = synchronized(activeTaskLock) { activeScope }
        val effectiveGen = when {
            expectedDisplayGeneration > 0L -> expectedDisplayGeneration
            scope != null &&
                scope.descriptor.executionId == executionId &&
                scope.descriptor.taskInstanceId == taskInstanceId &&
                scope.descriptor.taskAttempt == taskAttempt -> scope.descriptor.displayGeneration
            else -> 0L
        }
        try {
            combinedReceipt(resultFile, key, effectiveGen, scope)?.let { return it }
            if (awaitIfMissing && maxWaitMs > 0L) {
                waiters[key]?.await(maxWaitMs, TimeUnit.MILLISECONDS)
                val latestScope = synchronized(activeTaskLock) { activeScope }
                combinedReceipt(resultFile, key, effectiveGen, latestScope)?.let { return it }
            }
            return null
        } finally {
            waiters.remove(key)
            memoryReceipts.remove(key)
            synchronized(activeTaskLock) {
                val current = activeScope?.descriptor
                if (current != null &&
                    current.executionId == executionId &&
                    current.taskInstanceId == taskInstanceId &&
                    current.taskAttempt == taskAttempt
                ) {
                    recordCompletedActionLocked(current)
                    activeScope = null
                }
            }
        }
    }

    private fun recordCompletedActionLocked(descriptor: ActiveTaskDescriptorWire) {
        if (descriptor.executionId.isBlank()) return
        val actions = completedActionsByExecution.getOrPut(descriptor.executionId) { LinkedHashSet() }
        descriptor.entry.trim().lowercase().takeIf(String::isNotEmpty)?.let(actions::add)
        descriptor.taskName.trim().lowercase().takeIf(String::isNotEmpty)?.let(actions::add)
        while (completedActionsByExecution.size > MAX_TRACKED_EXECUTIONS) {
            val eldest = completedActionsByExecution.keys.firstOrNull() ?: break
            completedActionsByExecution.remove(eldest)
        }
    }

    private fun matchesTargetScope(
        receipt: AgentTaskResultWire?,
        key: ResultKey,
        expectedDisplayGeneration: Long,
    ): AgentTaskResultWire? {
        if (receipt == null) return null
        if (receipt.executionId != key.executionId) return null
        if (receipt.taskInstanceId != key.taskInstanceId) return null
        if (receipt.taskAttempt != key.taskAttempt) return null
        if (expectedDisplayGeneration > 0L && receipt.displayGeneration != expectedDisplayGeneration) return null
        return receipt
    }

    private fun combinedReceipt(
        file: File?,
        key: ResultKey,
        expectedDisplayGeneration: Long,
        scope: ActiveScope?,
    ): AgentTaskResultWire? {
        val fromFile = matchesTargetScope(readFileReceipt(file, scope), key, expectedDisplayGeneration)
        val fromMem = matchesTargetScope(memoryReceipts[key], key, expectedDisplayGeneration)
        return when {
            fromFile == null -> fromMem
            fromMem == null -> fromFile
            else -> AgentTaskResultParser.chooseMoreSpecificReceipt(fromFile, fromMem)
        }
    }

    private fun readFileReceipt(file: File?, scope: ActiveScope?): AgentTaskResultWire? {
        if (file == null || !file.isFile) return null
        val verified = resolveSafeChild(file.name) ?: return null
        if (verified.canonicalPath != file.canonicalPath) return null
        return runCatching {
            val text = verified.readText(Charsets.UTF_8)
            val parsed = AgentTaskResultParser.parseJson(text) ?: return@runCatching null
            AgentTaskResultParser.bindToActiveTask(
                parsed = parsed,
                activeTask = scope?.descriptor,
                allowUnscopedBinding = scope?.allowUnscopedBinding ?: false,
            )
        }.getOrNull()
    }

    /** 仅允许普通文件名且 canonical 严格位于 [resultDir] 内，防路径穿越与符号链接逃逸。 */
    internal fun resolveSafeChild(fileName: String): File? {
        if (fileName.isBlank() || fileName.contains('/') || fileName.contains('\\') || fileName.contains("..")) {
            return null
        }
        return runCatching {
            val rootCanon = resultDir.canonicalFile
            val candidate = File(rootCanon, fileName)
            val candCanon = candidate.canonicalFile
            val prefix = rootCanon.path.trimEnd(File.separatorChar) + File.separatorChar
            if (candCanon.path.startsWith(prefix)) candCanon else null
        }.getOrNull()
    }

    companion object {
        const val ENV_RESULT_DIR = "PETIT_RESULT_DIR"
        const val ACTIVE_TASK_FILE = "active_task.json"
        const val STOP_SIGNAL_FILE = "stop_signal.json"
        const val TASK_RESULT_PREFIX = "@@PETIT:TASK_RESULT@@"
        const val DEFAULT_RECEIPT_WAIT_MS = 150L
        const val DEFAULT_NON_WORLD_RECEIPT_WAIT_MS = 40L
        private const val MAX_RETAINED_RESULT_FILES = 64
        private const val MAX_TRACKED_EXECUTIONS = 16

        internal fun safeResultFileName(
            executionId: String,
            taskInstanceId: String,
            taskAttempt: Int,
        ): String {
            fun clean(raw: String): String =
                raw.replace(Regex("[^A-Za-z0-9._-]"), "_").take(48).ifBlank { "x" }
            return "res_${clean(executionId)}__${clean(taskInstanceId)}__a${taskAttempt}.json"
        }
    }
}

/** 将结构化线格式任务结果转为 App 权威 [TaskResult]。 */
fun TaskOutcomeWire.toTaskResult(): TaskResult {
    val parsedOutcome = TaskOutcome.fromWire(outcome)
        ?: when {
            cancelled -> TaskOutcome.CANCELLED
            success -> TaskOutcome.SUCCEEDED
            else -> TaskOutcome.FAILED
        }
    return TaskResult(
        taskName = taskName,
        success = parsedOutcome.isSuccess,
        message = message,
        taskInstanceId = taskInstanceId,
        taskAttempt = taskAttempt,
        outcome = parsedOutcome,
        errorCode = errorCode,
        causeEventId = causeEventId,
        eventId = eventId,
        frameworkStatus = frameworkStatus,
        businessConfirmed = businessConfirmed,
        displayGeneration = displayGeneration,
        lastStage = lastStage,
        evidence = evidence,
    )
}
