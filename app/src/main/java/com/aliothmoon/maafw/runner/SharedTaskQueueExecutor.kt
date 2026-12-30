package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.maa.MaaFrameworkLibrary
import com.aliothmoon.maafw.maa.MaaStatus
import com.sun.jna.Pointer
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject

/**
 * 共享队列执行器的单任务输入项（兼容特权端 [TaskPayload] 与无障碍端 [RunTask]）。
 */
data class SharedTaskQueueItem(
    val taskName: String,
    val entry: String,
    val pipelineOverrides: List<JsonObject>,
    val taskInstanceId: String,
    val taskAttempt: Int = 1,
    val providesWorldReady: Boolean = false,
    val requiresWorldReady: Boolean = false,
    val taskCategory: TaskCategory = TaskCategory.BUSINESS,
    val displayLabel: String = taskName,
)

/**
 * 双端（特权 [com.aliothmoon.maafw.remote.MaaRunner] / 无障碍 [LocalAccessibilityRunnerPort]）
 * 接入 [SharedTaskQueueExecutor] 的生命周期钩子；无副作用默认实现便于纯 JVM 单元测试。
 */
interface SharedTaskQueueHooks {
    /** 逻辑终态已提交（如看门狗超时中止），要求旧 worker 立即封口退出，严禁继续派发。 */
    fun isTerminated(): Boolean = false

    /** 将外部停止/失败熔断状态同步到 [coordinator]。 */
    fun syncStopState(coordinator: RunDispatchCoordinator) {}

    /** 判断本轮是否已收到任意停机请求（用户取消或业务失败熔断）。 */
    fun isAnyStopRequested(coordinator: RunDispatchCoordinator): Boolean =
        coordinator.isUserStopRequested() || coordinator.isFailureStopRequested()

    /** 获取当前生效显示代次（非严格模式可返回 0L）。 */
    fun resolveDisplayGeneration(): Long = 0L

    /** 任务前可选刷新 Tasker（如主屏旋转重建控制器）；返回 null 表示致命准备失败。 */
    fun refreshTaskerBeforeTask(currentTasker: Pointer): Pointer? = currentTasker

    /** 通知外部本任务即将进入执行阶段。 */
    fun onTaskStarting(spec: DispatchTaskSpec, item: SharedTaskQueueItem, totalTasks: Int) {}

    /** 即将向 MaaTaskerPostTask 投递任务（可用于标记冷启动态等）。 */
    fun onBeforeTaskPost(spec: DispatchTaskSpec, item: SharedTaskQueueItem) {}

    /** MaaTaskerWait 返回或投递被拒后的清理回调（在 finally 中保证执行）。 */
    fun onAfterTaskWait(spec: DispatchTaskSpec) {}

    /** 单任务权威结算后向外回报结果（含 BLOCKED / 拒绝 / 已执行）。 */
    fun onTaskSettled(spec: DispatchTaskSpec, item: SharedTaskQueueItem, outcome: TaskOutcomeWire) {}

    /** 失败、阻断或取消时安全抬起/释放全部触控。 */
    fun releaseTouchesSafely(coordinator: RunDispatchCoordinator) {}

    /** 强制冲刷 Agent 输出缓冲，保证直通结果行在读取回执前送达。 */
    fun flushAgents() {}

    fun logWarn(message: String) {}

    fun logInfo(message: String) {}

    /** 解析当前任务对应的目标游戏包名（优先任务级 override，再回退 piEnv 与 watchdog）；未知返回 null。 */
    fun resolveTargetPackage(item: SharedTaskQueueItem): String? = null

    /** 严格核验目标应用是否正运行在活跃后台虚拟屏（主屏或不确定一律返回 false）。 */
    fun isAppStrictlyOnVirtualDisplay(packageName: String): Boolean = false

    /** 采样 L4 受控重启判定所需的运行期诊断快照。 */
    fun captureRecoveryRuntimeSnapshot(item: SharedTaskQueueItem): RecoveryRuntimeSnapshot =
        RecoveryRuntimeSnapshot()

    /** 单调毫秒时钟（供 [AppRelaunchRecoveryGuard] 冷却计算；测试可注入虚拟时钟）。 */
    fun nowElapsedMs(): Long = System.currentTimeMillis()

    /** 执行 L4 受控重启（必要时重建虚拟屏），返回结构化结果。 */
    fun relaunchTargetAppForRecovery(
        packageName: String,
        recreateVd: Boolean,
        reason: String,
    ): L4RelaunchResult = L4RelaunchResult(
        ok = false,
        errorCode = RunErrorCode.APP_LAUNCH_FAILED,
        detail = "relaunch_hook_not_configured",
    )

    /** L4 重启后刷新 Tasker/Controller 并清理预恢复停机标记；返回 null 表示无法继续恢复。 */
    fun prepareTaskerAfterL4Relaunch(
        currentTasker: Pointer,
        relaunchResult: L4RelaunchResult,
    ): Pointer? = currentTasker
}

/**
 * Android 双 Runner 共享任务队列执行引擎。
 *
 * 收敛 `MaaRunner.executeTaskQueue` 与 `LocalAccessibilityRunnerPort.executeTaskLoop` 的重复核心逻辑：
 * - 依赖门槛判定与实时主世界零点击探针（`RequireLiveWorldProbe`）
 * - `PetitStartApp` 主世界 2 秒只读探针极速短路（后台虚拟屏已在主世界时跳过重复启动 Intent）
 * - 严格显示代次（`strictDisplayGeneration`）PostTask 前二次 fail-closed 核验
 * - AR-068 看门狗终结封口与 v6.0 停机竞态补发 `MaaTaskerPostStop`
 * - 统一队列级 L4 `RELAUNCH_AND_RESUME` 状态机（受 [AppRelaunchRecoveryGuard] 预算/冷却/敏感页/可重入护栏约束）
 * - `QueueResilienceTracker` 连续失败熔断 / `continueOnFailure` 弹性续跑
 * - 业务失败 PostStop 与用户取消区分、停止态排空等待
 */
object SharedTaskQueueExecutor {

    const val INVALID_ID: Long = 0L
    const val START_APP_ENTRY: String = "PetitStartApp"
    const val WORLD_PROBE_ENTRY: String = "PetitStartGame"
    const val WORLD_PROBE_OVERRIDE_JSON: String =
        """[{"PetitStartGame":{"custom_action_param":{"probe_only":true,"timeout_s":5.5,"hud_confirm_frames":1}}}]"""
    const val FAST_WORLD_PROBE_OVERRIDE_JSON: String =
        """[{"PetitStartGame":{"custom_action_param":{"probe_only":true,"timeout_s":2.0,"hud_confirm_frames":1}}}]"""
    const val RELAUNCH_START_GAME_OVERRIDE_JSON: String =
        """[{"PetitStartGame":{"custom_action_param":{"timeout_s":180.0}}}]"""
    private const val FAST_PROBE_RECEIPT_WAIT_MS: Long = 2_000L

    private val SECURITY_OR_SHIZUKU_TOKENS = listOf(
        "security_exception",
        "securityexception",
        "shizuku_lost",
        "shizukulost",
        "permission_denied",
        "inject_events",
    )

    private sealed interface FastSkipOutcome {
        data object NotApplicable : FastSkipOutcome
        data object FallbackToFullStartApp : FastSkipOutcome
        data class ShortCircuited(val settled: SettledTaskDecision) : FastSkipOutcome
        data object AbortedByStop : FastSkipOutcome
    }

    private sealed interface L4StepOutcome {
        val activeTasker: Pointer

        data class NotTriggered(override val activeTasker: Pointer) : L4StepOutcome

        data class StopQueueAfterSettled(
            override val activeTasker: Pointer,
            val settledSpec: DispatchTaskSpec,
            val settled: SettledTaskDecision,
        ) : L4StepOutcome

        data class WorldProviderRecovered(
            override val activeTasker: Pointer,
            val settledSpec: DispatchTaskSpec,
            val settled: SettledTaskDecision,
            val evidence: Map<String, String>,
        ) : L4StepOutcome

        data class ReadyToResumeTask(
            override val activeTasker: Pointer,
            val resumedDisplayGeneration: Long,
            val evidence: Map<String, String>,
        ) : L4StepOutcome
    }

    fun execute(
        lib: MaaFrameworkLibrary,
        initialTasker: Pointer,
        tasks: List<SharedTaskQueueItem>,
        resilienceConfig: QueueResilienceConfig,
        coordinator: RunDispatchCoordinator,
        resultChannel: AgentResultChannel,
        hasAgents: Boolean,
        receiptWaitMs: Long = AgentResultChannel.DEFAULT_RECEIPT_WAIT_MS,
        logTag: String = "SharedTaskQueueExecutor",
        hooks: SharedTaskQueueHooks = object : SharedTaskQueueHooks {},
        recoveryPolicy: AppRecoveryPolicyConfig = AppRecoveryPolicyConfig(),
        recoveryGuard: AppRelaunchRecoveryGuard = AppRelaunchRecoveryGuard(),
    ): RunSummaryWire {
        val executionId = coordinator.executionId
        var activeTasker = initialTasker
        val resilience = QueueResilienceTracker(resilienceConfig)
        recoveryGuard.resetForNewRun()
        var l4RecoverySeq = 0

        for ((index, item) in tasks.withIndex()) {
            if (hooks.isTerminated()) {
                hooks.releaseTouchesSafely(coordinator)
                lib.MaaTaskerPostStop(activeTasker)
                break
            }
            hooks.syncStopState(coordinator)

            val refreshed = hooks.refreshTaskerBeforeTask(activeTasker)
            if (refreshed == null) {
                return coordinator.buildRunSummary(
                    fatalOutcome = RunOutcome.PREPARE_FAILED,
                    fatalReason = PrepareFailureCode.CONTROLLER_CREATE,
                    currentDisplayGeneration = hooks.resolveDisplayGeneration(),
                )
            }
            activeTasker = refreshed

            val spec = buildTaskSpec(index, item, coordinator)
            val activeGen = hooks.resolveDisplayGeneration()
            var decision = coordinator.evaluateBeforeDispatch(spec, activeGen)
            if (decision is DispatchDecision.RequireLiveWorldProbe) {
                val probeDecision = runLiveWorldProbe(
                    lib = lib,
                    currentTasker = activeTasker,
                    spec = spec,
                    coordinator = coordinator,
                    resultChannel = resultChannel,
                    hasAgents = hasAgents,
                    receiptWaitMs = receiptWaitMs,
                    hooks = hooks,
                )
                if (probeDecision == null) {
                    // 探针执行期间被看门狗或外部逻辑终结，已清理触控并 PostStop
                    break
                }
                decision = probeDecision
            }

            when (decision) {
                DispatchDecision.CancelRun -> {
                    hooks.releaseTouchesSafely(coordinator)
                    lib.MaaTaskerPostStop(activeTasker)
                    break
                }

                is DispatchDecision.BlockTask -> {
                    if (decision.needTouchCleanup) {
                        hooks.releaseTouchesSafely(coordinator)
                    }
                    // 零 MaaTaskerPostTask、零业务触控：直接回报 BLOCKED 与首因 causeEventId
                    hooks.onTaskSettled(spec, item, decision.outcome)
                    continue
                }

                DispatchDecision.ExecuteTask,
                DispatchDecision.RequireLiveWorldProbe,
                -> Unit
            }

            if (hooks.isTerminated()) {
                hooks.releaseTouchesSafely(coordinator)
                lib.MaaTaskerPostStop(activeTasker)
                break
            }

            // 严格虚拟屏模式下，PostTask 前再次核对实时 displayGeneration，确保探针或准备期间丢屏 fail-closed
            var dispatchGen = hooks.resolveDisplayGeneration()
            if (coordinator.strictDisplayGeneration && dispatchGen != activeGen) {
                when (val recheck = coordinator.evaluateBeforeDispatch(spec, dispatchGen)) {
                    DispatchDecision.CancelRun -> {
                        hooks.releaseTouchesSafely(coordinator)
                        lib.MaaTaskerPostStop(activeTasker)
                        break
                    }

                    is DispatchDecision.BlockTask -> {
                        if (recheck.needTouchCleanup) {
                            hooks.releaseTouchesSafely(coordinator)
                        }
                        hooks.onTaskSettled(spec, item, recheck.outcome)
                        continue
                    }

                    DispatchDecision.ExecuteTask,
                    DispatchDecision.RequireLiveWorldProbe,
                    -> Unit
                }
            }

            hooks.onTaskStarting(spec, item, tasks.size)

            // 阶段一 MVP：执行 PetitStartApp 前，若目标游戏已在后台虚拟屏主世界就绪，走 2 秒快速只读探针短路
            if (recoveryPolicy.skipStartAppWhenInWorld && isStartAppItem(item)) {
                when (
                    val fastSkip = tryFastSkipStartAppIfInWorld(
                        lib = lib,
                        currentTasker = activeTasker,
                        spec = spec,
                        item = item,
                        coordinator = coordinator,
                        resultChannel = resultChannel,
                        hasAgents = hasAgents,
                        receiptWaitMs = receiptWaitMs,
                        logTag = logTag,
                        hooks = hooks,
                    )
                ) {
                    FastSkipOutcome.NotApplicable -> Unit

                    FastSkipOutcome.FallbackToFullStartApp -> {
                        // 快速探针未命中后复核严格显示代次，防止探针期间丢屏仍向失效屏派发 StartApp
                        val postProbeGen = hooks.resolveDisplayGeneration()
                        if (coordinator.strictDisplayGeneration && postProbeGen != dispatchGen) {
                            when (val recheck = coordinator.evaluateBeforeDispatch(spec, postProbeGen)) {
                                DispatchDecision.CancelRun -> {
                                    hooks.releaseTouchesSafely(coordinator)
                                    lib.MaaTaskerPostStop(activeTasker)
                                    break
                                }

                                is DispatchDecision.BlockTask -> {
                                    if (recheck.needTouchCleanup) {
                                        hooks.releaseTouchesSafely(coordinator)
                                    }
                                    hooks.onTaskSettled(spec, item, recheck.outcome)
                                    continue
                                }

                                DispatchDecision.ExecuteTask,
                                DispatchDecision.RequireLiveWorldProbe,
                                -> Unit
                            }
                        }
                        dispatchGen = postProbeGen
                    }

                    is FastSkipOutcome.ShortCircuited -> {
                        hooks.onTaskSettled(spec, item, fastSkip.settled.outcome)
                        resilience.onTaskSettled(
                            outcome = fastSkip.settled.outcome,
                            userCancelled = coordinator.isUserStopRequested(),
                            displayInvalid = coordinator.stopOrigin == StopOrigin.DISPLAY_INVALID,
                        )
                        continue
                    }

                    FastSkipOutcome.AbortedByStop -> {
                        break
                    }
                }
            }

            val overrides = JsonArray(item.pipelineOverrides).toString()
            var currentSpec = spec
            var currentDispatchGen = dispatchGen
            var recoveredByL4 = false
            var lastL4Evidence: Map<String, String> = emptyMap()
            var finalStatus = MaaStatus.FAILED
            var finalSettled: SettledTaskDecision? = null
            var settledSpec = spec
            var abortedQueue = false
            var alreadySettledAndEmitted = false

            // 受 AppRelaunchRecoveryGuard 驱动的单任务 L4 恢复循环：
            // 仅在守卫允许且重启+进服均成功时递增 taskAttempt 续跑；预算/冷却/敏感页/取消或进服失败立即退出，绝不死循环。
            while (true) {
                val resultFile = resultChannel.prepareForTask(
                    executionId = executionId,
                    taskInstanceId = currentSpec.taskInstanceId,
                    taskAttempt = currentSpec.taskAttempt,
                    displayGeneration = currentDispatchGen,
                    taskName = currentSpec.taskName,
                    entry = currentSpec.entry,
                )

                hooks.onBeforeTaskPost(currentSpec, item)
                val taskId = lib.MaaTaskerPostTask(activeTasker, item.entry, overrides)
                if (taskId == INVALID_ID) {
                    hooks.onAfterTaskWait(currentSpec)
                    if (hooks.isTerminated()) {
                        hooks.releaseTouchesSafely(coordinator)
                        lib.MaaTaskerPostStop(activeTasker)
                        abortedQueue = true
                        break
                    }
                    hooks.syncStopState(coordinator)
                    val settled = coordinator.settlePostTaskRejected(currentSpec, hooks.resolveDisplayGeneration())
                    if (settled.needTouchCleanup) {
                        hooks.releaseTouchesSafely(coordinator)
                    }
                    hooks.onTaskSettled(currentSpec, item, settled.outcome)
                    alreadySettledAndEmitted = true
                    if (settled.haltRemainingTasks || lib.MaaTaskerStopping(activeTasker).toInt() != 0) {
                        abortedQueue = true
                    }
                    break
                }

                // v6.0 停机竞态防护：停机请求若落在前置检查与 PostTask 之间，空闲 Tasker 已结束旧停机，补发 PostStop
                if (hooks.isTerminated() || hooks.isAnyStopRequested(coordinator)) {
                    lib.MaaTaskerPostStop(activeTasker)
                }

                val status = try {
                    lib.MaaTaskerWait(activeTasker, taskId)
                } finally {
                    hooks.onAfterTaskWait(currentSpec)
                }
                hooks.flushAgents()
                if (hooks.isTerminated()) {
                    hooks.releaseTouchesSafely(coordinator)
                    lib.MaaTaskerPostStop(activeTasker)
                    abortedQueue = true
                    break
                }
                hooks.syncStopState(coordinator)

                val receipt = resultChannel.readReceipt(
                    executionId = executionId,
                    taskInstanceId = currentSpec.taskInstanceId,
                    taskAttempt = currentSpec.taskAttempt,
                    resultFile = resultFile,
                    awaitIfMissing = hasAgents,
                    maxWaitMs = if (currentSpec.providesWorldReady) {
                        receiptWaitMs
                    } else {
                        minOf(receiptWaitMs, AgentResultChannel.DEFAULT_NON_WORLD_RECEIPT_WAIT_MS)
                    },
                )

                val afterTaskGen = hooks.resolveDisplayGeneration()
                finalStatus = status
                settledSpec = currentSpec

                if (recoveryPolicy.anyAutoRelaunchEnabled &&
                    coordinator.wouldSettleAsRecoverableFailure(currentSpec, status, receipt, afterTaskGen)
                ) {
                    val step = attemptL4RelaunchAndStartGame(
                        lib = lib,
                        currentTasker = activeTasker,
                        spec = currentSpec,
                        item = item,
                        failedStatus = status,
                        failedReceipt = receipt,
                        afterTaskGen = afterTaskGen,
                        coordinator = coordinator,
                        resultChannel = resultChannel,
                        hasAgents = hasAgents,
                        receiptWaitMs = receiptWaitMs,
                        recoveryPolicy = recoveryPolicy,
                        recoveryGuard = recoveryGuard,
                        nextRecoverySeq = { ++l4RecoverySeq },
                        logTag = logTag,
                        hooks = hooks,
                    )
                    activeTasker = step.activeTasker
                    when (step) {
                        is L4StepOutcome.NotTriggered -> {
                            val (startFallbackCode, startExtraEvidence) =
                                resolveStartAppFailureFallback(item, status, receipt, hooks)
                            finalSettled = coordinator.settleExecutedTask(
                                task = currentSpec,
                                frameworkStatus = status,
                                receipt = receipt,
                                currentDisplayGeneration = afterTaskGen,
                                extraEvidence = lastL4Evidence + startExtraEvidence,
                                fallbackErrorCode = startFallbackCode,
                            )
                            break
                        }

                        is L4StepOutcome.StopQueueAfterSettled -> {
                            settledSpec = step.settledSpec
                            finalSettled = step.settled
                            abortedQueue = true
                            break
                        }

                        is L4StepOutcome.WorldProviderRecovered -> {
                            settledSpec = step.settledSpec
                            finalSettled = step.settled
                            finalStatus = MaaStatus.SUCCEEDED
                            recoveredByL4 = true
                            lastL4Evidence = step.evidence
                            // 启动/进服类任务恢复到主世界尚未经受业务运行检验，仅记录恢复起跑点，
                            // 留待后续业务任务稳定运行满 60s 或成功完成后再归零已用预算。
                            recoveryGuard.recordRecoveryResumed(hooks.nowElapsedMs())
                            break
                        }

                        is L4StepOutcome.ReadyToResumeTask -> {
                            recoveredByL4 = true
                            lastL4Evidence = step.evidence
                            currentDispatchGen = step.resumedDisplayGeneration
                            currentSpec = currentSpec.copy(taskAttempt = currentSpec.taskAttempt + 1)
                            // 在业务任务即将重新执行前记录恢复起点，供 60s 稳定运行重置窗口判断
                            recoveryGuard.recordRecoveryResumed(hooks.nowElapsedMs())
                            hooks.logInfo(
                                "$logTag: L4 PetitStartGame confirmed main world; " +
                                    "resuming reentrant task=${currentSpec.taskName} attempt=${currentSpec.taskAttempt}",
                            )
                            continue
                        }
                    }
                }

                val (startFallbackCode, startExtraEvidence) =
                    resolveStartAppFailureFallback(item, status, receipt, hooks)
                finalSettled = coordinator.settleExecutedTask(
                    task = currentSpec,
                    frameworkStatus = status,
                    receipt = receipt,
                    currentDisplayGeneration = afterTaskGen,
                    extraEvidence = lastL4Evidence + startExtraEvidence,
                    fallbackErrorCode = startFallbackCode,
                )
                break
            }

            if (alreadySettledAndEmitted) {
                if (abortedQueue) break
                continue
            }

            val settled = finalSettled
            if (settled == null) {
                if (abortedQueue) break
                continue
            }
            if (settled.needTouchCleanup) {
                hooks.releaseTouchesSafely(coordinator)
            }
            if ((recoveredByL4 || recoveryGuard.lastRecoveryResumedElapsedMs >= 0L) &&
                settled.outcome.success &&
                recoveryPolicy.autoRelaunchResetAttemptsOnRecovery &&
                !settledSpec.providesWorldReady
            ) {
                recoveryGuard.recordRecoveredTaskSucceeded()
            }
            hooks.onTaskSettled(settledSpec, item, settled.outcome)

            if (abortedQueue) {
                break
            }

            val shouldBreak = settleResilienceAndStopWait(
                lib = lib,
                activeTasker = activeTasker,
                status = finalStatus,
                settled = settled,
                resilience = resilience,
                coordinator = coordinator,
                logTag = logTag,
                hooks = hooks,
            )
            if (shouldBreak) {
                break
            }
        }

        return coordinator.buildRunSummary(
            currentDisplayGeneration = hooks.resolveDisplayGeneration(),
        )
    }

    private fun settleResilienceAndStopWait(
        lib: MaaFrameworkLibrary,
        activeTasker: Pointer,
        status: Int,
        settled: SettledTaskDecision,
        resilience: QueueResilienceTracker,
        coordinator: RunDispatchCoordinator,
        logTag: String,
        hooks: SharedTaskQueueHooks,
    ): Boolean {
        val resilienceAction = resilience.onTaskSettled(
            outcome = settled.outcome,
            userCancelled = coordinator.isUserStopRequested(),
            displayInvalid = coordinator.stopOrigin == StopOrigin.DISPLAY_INVALID,
        )
        when (resilienceAction) {
            is QueueResilienceAction.TripCircuitBreaker -> {
                hooks.logWarn(
                    "$logTag: queue circuit breaker tripped after " +
                        "${resilienceAction.consecutiveFailures}/${resilienceAction.maxConsecutiveFailures} " +
                        "consecutive failures (${resilienceAction.failedTasks.joinToString(", ")})",
                )
                return true
            }

            is QueueResilienceAction.ContinueAfterFailure -> {
                hooks.logWarn(
                    "$logTag: task ${resilienceAction.taskName} failed " +
                        "(${resilienceAction.consecutiveFailures}/${resilienceAction.maxConsecutiveFailures} consecutive), " +
                        "continuing queue due to continueOnFailure",
                )
            }

            QueueResilienceAction.ResetAndContinue,
            QueueResilienceAction.DefaultPolicy,
            -> {
                if (settled.haltRemainingTasks) {
                    return true
                }
            }
        }

        // 业务失败引起的 PostStop（如进游超时）不改记为用户取消：
        // 等待本次 Tasker 退出停止态后继续遍历，让后继 requiresWorldReady 任务明确标 BLOCKED 并引用首因。
        if (status == MaaStatus.CANCELLED || lib.MaaTaskerStopping(activeTasker).toInt() != 0) {
            MaaNativeHelpers.awaitTaskerStopped(
                lib = lib,
                handle = activeTasker,
                onWaiting = { hooks.logInfo("$logTag: tasker still stopping, waiting for the running task to exit") },
                onStopped = { elapsed -> hooks.logInfo("$logTag: tasker stopped after ${elapsed}ms") },
            )
            if (coordinator.isUserStopRequested() && coordinator.primaryCauseEventId == null) {
                return true
            }
        }
        return false
    }

    private fun isStartAppItem(item: SharedTaskQueueItem): Boolean =
        item.entry == START_APP_ENTRY || item.taskName == START_APP_ENTRY

    private fun resolveStartAppFailureFallback(
        item: SharedTaskQueueItem,
        frameworkStatus: Int,
        receipt: AgentTaskResultWire?,
        hooks: SharedTaskQueueHooks,
    ): Pair<String?, Map<String, String>> {
        if (frameworkStatus == MaaStatus.SUCCEEDED || receipt != null || !isStartAppItem(item)) {
            return null to emptyMap()
        }
        val outcome = runCatching {
            hooks.captureRecoveryRuntimeSnapshot(item).diagnostics.lastAppStartOutcome.trim()
        }.getOrDefault("")
        val mapped = RunErrorCode.fromAppStartOutcome(outcome)
        val extra = if (outcome.isNotEmpty()) mapOf("lastAppStartOutcome" to outcome) else emptyMap()
        return mapped to extra
    }

    internal fun isQueueItemReentrant(spec: DispatchTaskSpec): Boolean {
        val primary = spec.taskName.trim()
        val entry = spec.entry.trim()
        if (primary.isEmpty()) return AppRelaunchRecoveryGuard.isTaskReentrant(entry)
        if (entry.isEmpty() || primary == entry) return AppRelaunchRecoveryGuard.isTaskReentrant(primary)
        return if (primary.startsWith("Petit")) {
            AppRelaunchRecoveryGuard.isTaskReentrant(primary) && AppRelaunchRecoveryGuard.isTaskReentrant(entry)
        } else {
            AppRelaunchRecoveryGuard.isTaskReentrant(entry)
        }
    }

    private fun containsSecurityOrShizukuMarker(raw: String?): Boolean {
        if (raw.isNullOrBlank()) return false
        val lower = raw.lowercase()
        return SECURITY_OR_SHIZUKU_TOKENS.any { it in lower }
    }

    /**
     * 阶段一主世界快速短路：确认目标应用严格位于后台虚拟屏后，投递 2 秒只读 `PetitStartGame` 探针。
     * 命中主世界 HUD 直接记 `PetitStartApp` 成功并跳过重复启动；未命中则零副作用回退完整 `PetitStartApp`。
     */
    private fun tryFastSkipStartAppIfInWorld(
        lib: MaaFrameworkLibrary,
        currentTasker: Pointer,
        spec: DispatchTaskSpec,
        item: SharedTaskQueueItem,
        coordinator: RunDispatchCoordinator,
        resultChannel: AgentResultChannel,
        hasAgents: Boolean,
        receiptWaitMs: Long,
        logTag: String,
        hooks: SharedTaskQueueHooks,
    ): FastSkipOutcome {
        val targetPkg = hooks.resolveTargetPackage(item)?.trim()?.takeIf(String::isNotEmpty)
            ?: return FastSkipOutcome.NotApplicable
        if (!hooks.isAppStrictlyOnVirtualDisplay(targetPkg)) {
            return FastSkipOutcome.NotApplicable
        }
        if (hooks.isTerminated() || hooks.isAnyStopRequested(coordinator)) {
            hooks.releaseTouchesSafely(coordinator)
            lib.MaaTaskerPostStop(currentTasker)
            return FastSkipOutcome.AbortedByStop
        }

        val probeInstanceId = "${coordinator.executionId}:start_app_fast_probe:${spec.index}"
        val preProbeGen = hooks.resolveDisplayGeneration()
        val probeResultFile = resultChannel.prepareForTask(
            executionId = coordinator.executionId,
            taskInstanceId = probeInstanceId,
            taskAttempt = 1,
            displayGeneration = preProbeGen,
            taskName = WORLD_PROBE_ENTRY,
            entry = WORLD_PROBE_ENTRY,
        )
        val probeId = lib.MaaTaskerPostTask(currentTasker, WORLD_PROBE_ENTRY, FAST_WORLD_PROBE_OVERRIDE_JSON)
        if (probeId == INVALID_ID) {
            hooks.logInfo("$logTag: fast world probe PostTask rejected for target=$targetPkg; falling back to full PetitStartApp")
            return FastSkipOutcome.FallbackToFullStartApp
        }
        if (hooks.isTerminated() || hooks.isAnyStopRequested(coordinator)) {
            lib.MaaTaskerPostStop(currentTasker)
        }
        val probeStatus = lib.MaaTaskerWait(currentTasker, probeId)
        hooks.flushAgents()
        if (hooks.isTerminated()) {
            hooks.releaseTouchesSafely(coordinator)
            lib.MaaTaskerPostStop(currentTasker)
            return FastSkipOutcome.AbortedByStop
        }
        hooks.syncStopState(coordinator)
        if (hooks.isAnyStopRequested(coordinator)) {
            if (probeStatus == MaaStatus.CANCELLED || lib.MaaTaskerStopping(currentTasker).toInt() != 0) {
                MaaNativeHelpers.awaitTaskerStopped(lib = lib, handle = currentTasker)
            }
            val settled = coordinator.settleExecutedTask(spec, MaaStatus.CANCELLED, null, hooks.resolveDisplayGeneration())
            if (settled.needTouchCleanup) hooks.releaseTouchesSafely(coordinator)
            hooks.onTaskSettled(spec, item, settled.outcome)
            return FastSkipOutcome.AbortedByStop
        }

        val probeReceipt = resultChannel.readReceipt(
            executionId = coordinator.executionId,
            taskInstanceId = probeInstanceId,
            taskAttempt = 1,
            resultFile = probeResultFile,
            awaitIfMissing = hasAgents,
            maxWaitMs = minOf(receiptWaitMs, FAST_PROBE_RECEIPT_WAIT_MS),
        )
        val afterGen = hooks.resolveDisplayGeneration()
        val displayGenOk = !coordinator.strictDisplayGeneration ||
            (afterGen > 0L && afterGen == coordinator.currentFrozenDisplayGeneration)
        val validProbeReceipt = coordinator.isValidatedReceipt(
            receipt = probeReceipt,
            expectedTaskInstanceId = probeInstanceId,
            expectedTaskAttempt = 1,
            expectedDisplayGeneration = afterGen,
        )
        if (displayGenOk &&
            probeStatus == MaaStatus.SUCCEEDED &&
            validProbeReceipt != null &&
            validProbeReceipt.success &&
            validProbeReceipt.worldReady
        ) {
            hooks.logInfo(
                "$logTag: target=$targetPkg already in main world on virtual display; " +
                    "skipped redundant PetitStartApp intent and 2500ms launch delay (fast_world_probe_hit)",
            )
            val settled = coordinator.settleStartAppFastPathHit(
                task = spec,
                probeReceipt = validProbeReceipt,
                currentDisplayGeneration = afterGen,
                targetPackage = targetPkg,
            )
            return FastSkipOutcome.ShortCircuited(settled)
        }

        if (probeStatus == MaaStatus.CANCELLED || lib.MaaTaskerStopping(currentTasker).toInt() != 0) {
            MaaNativeHelpers.awaitTaskerStopped(lib = lib, handle = currentTasker)
        }
        hooks.logInfo(
            "$logTag: fast world probe did not confirm main world for target=$targetPkg " +
                "(status=${RunDispatchCoordinator.statusText(probeStatus)}, worldReady=${validProbeReceipt?.worldReady}); " +
                "falling back to full PetitStartApp",
        )
        return FastSkipOutcome.FallbackToFullStartApp
    }

    /**
     * 统一队列级 L4 `RELAUNCH_AND_RESUME` 单轮重启与进服恢复：
     * 1. 交由 [AppRelaunchRecoveryGuard.evaluate] 严格裁决（开关/用户取消/主屏/敏感页/权限失联/冷启动窗/非可重入/预算/冷却/60s 稳定运行重置）；
     * 2. 放行后执行受控重启（必要时重建 VD 并强制重建原生 Tasker/Controller）→ 运行 180s 超时 `PetitStartGame` 进服恢复；
     * 3. 进服成功且未触碰敏感页时返回 [L4StepOutcome.ReadyToResumeTask] 交由调用方外层 `while` 循环续跑；
     * 4. 拉起失败、Tasker 刷新失败、进服失败或遇敏感页立即止损停队列，绝不二次连杀。
     */
    private fun attemptL4RelaunchAndStartGame(
        lib: MaaFrameworkLibrary,
        currentTasker: Pointer,
        spec: DispatchTaskSpec,
        item: SharedTaskQueueItem,
        failedStatus: Int,
        failedReceipt: AgentTaskResultWire?,
        afterTaskGen: Long,
        coordinator: RunDispatchCoordinator,
        resultChannel: AgentResultChannel,
        hasAgents: Boolean,
        receiptWaitMs: Long,
        recoveryPolicy: AppRecoveryPolicyConfig,
        recoveryGuard: AppRelaunchRecoveryGuard,
        nextRecoverySeq: () -> Int,
        logTag: String,
        hooks: SharedTaskQueueHooks,
    ): L4StepOutcome {
        if (!recoveryPolicy.anyAutoRelaunchEnabled) {
            return L4StepOutcome.NotTriggered(currentTasker)
        }
        val snapshot = hooks.captureRecoveryRuntimeSnapshot(item)
        val validReceipt = coordinator.isValidatedReceipt(
            receipt = failedReceipt,
            expectedTaskInstanceId = spec.taskInstanceId,
            expectedTaskAttempt = spec.taskAttempt,
            expectedDisplayGeneration = afterTaskGen,
        )
        val receiptDetail = listOfNotNull(
            validReceipt?.errorCode,
            validReceipt?.detail,
            validReceipt?.message,
        ).filter(String::isNotBlank).joinToString(" ").ifBlank { null }
        val stopReasonText = listOfNotNull(
            snapshot.failureStopCode,
            snapshot.failureStopReason,
        ).filter(String::isNotBlank).joinToString(" ").ifBlank { null }

        val userCancelledNow = coordinator.isUserStopRequested() || snapshot.userCancelled
        val sensitiveActive = snapshot.sensitiveScreenActive ||
            AppRelaunchRecoveryGuard.isSensitiveGuardDetail(receiptDetail, validReceipt?.lastStage) ||
            AppRelaunchRecoveryGuard.isSensitiveGuardDetail(stopReasonText, null)
        val securityOrShizuku = snapshot.securityExceptionOrShizukuLost ||
            snapshot.diagnostics.lastDirectFailureSecurityException ||
            snapshot.diagnostics.shellFallbackDenied ||
            containsSecurityOrShizukuMarker(receiptDetail) ||
            containsSecurityOrShizukuMarker(stopReasonText)
        val gameRestarted = AppRelaunchRecoveryGuard.isGameRestartedDetail(receiptDetail, stopReasonText)
        val nowMs = hooks.nowElapsedMs()

        val decision = recoveryGuard.evaluate(
            L4RelaunchInput(
                enabled = recoveryPolicy.autoRelaunchEnabled,
                maxAttempts = recoveryPolicy.effectiveMaxRelaunchAttempts,
                cooldownMs = AppRelaunchRecoveryGuard.DEFAULT_COOLDOWN_MS,
                nowElapsedMs = nowMs,
                displayId = snapshot.displayId,
                userCancelled = userCancelledNow,
                sensitiveScreenActive = sensitiveActive,
                inColdStartWindow = snapshot.inColdStartWindow || snapshot.diagnostics.inColdStartWindow,
                securityExceptionOrShizukuLost = securityOrShizuku,
                watchdogAppDied = snapshot.watchdogAppDied,
                taskReportedGameRestarted = gameRestarted,
                l1ToL3CircuitBroken = snapshot.diagnostics.l1ToL3CircuitBroken,
                consecutiveDirectDrops = snapshot.diagnostics.consecutiveDirectFailures,
                needsVirtualDisplayRecreate = snapshot.diagnostics.needsVirtualDisplayRecreate,
                staleFrameBlocked = snapshot.staleFrameBlocked,
                taskReentrant = isQueueItemReentrant(spec),
                allowUnexpectedTaskFailure = recoveryPolicy.autoRelaunchOnUnexpectedTaskFailure,
                taskFailedUnexpectedly = !userCancelledNow && !sensitiveActive,
                resetAttemptsOnRecovery = recoveryPolicy.autoRelaunchResetAttemptsOnRecovery,
            ),
        )
        if (!decision.shouldRelaunch) {
            if (recoveryPolicy.anyAutoRelaunchEnabled) {
                hooks.logInfo(
                    "$logTag: L4 relaunch denied for task=${spec.taskName} " +
                        "(kind=${decision.kind}, category=${decision.category}, reason=${decision.reason})",
                )
            }
            return L4StepOutcome.NotTriggered(currentTasker)
        }

        val targetPkg = hooks.resolveTargetPackage(item)?.trim()?.takeIf(String::isNotEmpty)
        if (targetPkg == null) {
            hooks.logWarn("$logTag: L4 relaunch skipped for task=${spec.taskName}: target package unavailable")
            return L4StepOutcome.NotTriggered(currentTasker)
        }

        if (failedStatus == MaaStatus.CANCELLED || lib.MaaTaskerStopping(currentTasker).toInt() != 0) {
            MaaNativeHelpers.awaitTaskerStopped(
                lib = lib,
                handle = currentTasker,
                onWaiting = { hooks.logInfo("$logTag: awaiting tasker stop before L4 relaunch") },
                onStopped = { elapsed -> hooks.logInfo("$logTag: tasker stopped after ${elapsed}ms before L4 relaunch") },
            )
        }
        hooks.releaseTouchesSafely(coordinator)
        hooks.syncStopState(coordinator)
        if (hooks.isTerminated() || coordinator.isUserStopRequested()) {
            return L4StepOutcome.NotTriggered(currentTasker)
        }

        val recoverySeq = nextRecoverySeq()
        recoveryGuard.recordRelaunchExecuted(nowMs, decision.reason)
        hooks.logWarn(
            "$logTag: L4 RELAUNCH_AND_RESUME starting for task=${spec.taskName} pkg=$targetPkg " +
                "attempt=${decision.attemptNumber}/${recoveryPolicy.effectiveMaxRelaunchAttempts} " +
                "seq=$recoverySeq recreateVd=${decision.shouldRecreateVd} reason=${decision.reason}",
        )
        val relaunchResult = hooks.relaunchTargetAppForRecovery(
            packageName = targetPkg,
            recreateVd = decision.shouldRecreateVd,
            reason = decision.reason,
        )
        val baseL4Evidence = linkedMapOf(
            "l4Triggered" to "true",
            "l4Attempt" to decision.attemptNumber.toString(),
            "l4Seq" to recoverySeq.toString(),
            "l4Reason" to decision.reason,
            "l4Decision" to decision.kind.name,
            "l4RecreatedVd" to relaunchResult.recreatedVd.toString(),
            "l4RelaunchOk" to relaunchResult.ok.toString(),
            "l4TargetPackage" to targetPkg,
        ).apply {
            if (relaunchResult.displayId > 0) put("l4DisplayId", relaunchResult.displayId.toString())
            if (relaunchResult.prevDisplayGeneration > 0L) {
                put("l4PrevDisplayGeneration", relaunchResult.prevDisplayGeneration.toString())
            }
            if (relaunchResult.newDisplayGeneration > 0L) {
                put("l4NewDisplayGeneration", relaunchResult.newDisplayGeneration.toString())
            }
            if (relaunchResult.firstFrameMs >= 0L) put("l4FirstFrameMs", relaunchResult.firstFrameMs.toString())
            if (relaunchResult.errorCode.isNotBlank()) put("l4ErrorCode", relaunchResult.errorCode)
            if (relaunchResult.detail.isNotBlank()) put("l4Detail", relaunchResult.detail)
        }

        if (!relaunchResult.ok) {
            val errCode = relaunchResult.errorCode.ifBlank { RunErrorCode.APP_LAUNCH_FAILED }
            val failDetail = relaunchResult.detail.ifBlank { "l4_relaunch_failed: $errCode" }
            hooks.logWarn("$logTag: L4 relaunch failed for pkg=$targetPkg ($errCode: $failDetail); stopping queue")
            val settled = coordinator.settleL4RecoveryFailed(
                task = spec,
                errorCode = errCode,
                message = failDetail,
                currentDisplayGeneration = hooks.resolveDisplayGeneration(),
                extraEvidence = baseL4Evidence,
            )
            return L4StepOutcome.StopQueueAfterSettled(currentTasker, spec, settled)
        }

        hooks.syncStopState(coordinator)
        if (hooks.isTerminated() || coordinator.isUserStopRequested()) {
            val settled = coordinator.settleExecutedTask(
                task = spec,
                frameworkStatus = MaaStatus.CANCELLED,
                receipt = null,
                currentDisplayGeneration = hooks.resolveDisplayGeneration(),
                extraEvidence = baseL4Evidence,
            )
            return L4StepOutcome.StopQueueAfterSettled(currentTasker, spec, settled)
        }

        val effectiveGen = relaunchResult.newDisplayGeneration.takeIf { it > 0L } ?: hooks.resolveDisplayGeneration()
        coordinator.prepareForL4Recovery(newDisplayGeneration = effectiveGen)
        val refreshedTasker = hooks.prepareTaskerAfterL4Relaunch(currentTasker, relaunchResult)
        if (refreshedTasker == null) {
            hooks.logWarn("$logTag: L4 tasker refresh failed after relaunch; stopping queue")
            val settled = coordinator.settleL4RecoveryFailed(
                task = spec,
                errorCode = RunErrorCode.RELAUNCH_RECOVERY_FAILED,
                message = "l4_tasker_refresh_failed",
                currentDisplayGeneration = hooks.resolveDisplayGeneration(),
                extraEvidence = baseL4Evidence,
            )
            return L4StepOutcome.StopQueueAfterSettled(currentTasker, spec, settled)
        }

        // 执行带 180s 超时的 PetitStartGame 进服恢复
        val startGameGen = hooks.resolveDisplayGeneration().takeIf { it > 0L } ?: effectiveGen
        val startGameSpec = DispatchTaskSpec(
            index = spec.index,
            taskName = WORLD_PROBE_ENTRY,
            entry = WORLD_PROBE_ENTRY,
            taskInstanceId = "${coordinator.executionId}:l4_start_game:${spec.index}:r$recoverySeq",
            taskAttempt = 1,
            providesWorldReady = true,
            requiresWorldReady = false,
            taskCategory = TaskCategory.WORLD_PROVIDER,
        )
        val startGameItem = SharedTaskQueueItem(
            taskName = WORLD_PROBE_ENTRY,
            entry = WORLD_PROBE_ENTRY,
            pipelineOverrides = emptyList(),
            taskInstanceId = startGameSpec.taskInstanceId,
            taskAttempt = 1,
            providesWorldReady = true,
            requiresWorldReady = false,
            taskCategory = TaskCategory.WORLD_PROVIDER,
        )
        val startResultFile = resultChannel.prepareForTask(
            executionId = coordinator.executionId,
            taskInstanceId = startGameSpec.taskInstanceId,
            taskAttempt = 1,
            displayGeneration = startGameGen,
            taskName = WORLD_PROBE_ENTRY,
            entry = WORLD_PROBE_ENTRY,
        )
        hooks.onBeforeTaskPost(startGameSpec, startGameItem)
        val startTaskId = lib.MaaTaskerPostTask(refreshedTasker, WORLD_PROBE_ENTRY, RELAUNCH_START_GAME_OVERRIDE_JSON)
        if (startTaskId == INVALID_ID) {
            hooks.onAfterTaskWait(startGameSpec)
            hooks.logWarn("$logTag: L4 PetitStartGame PostTask rejected; stopping queue")
            val settled = coordinator.settleL4RecoveryFailed(
                task = spec,
                errorCode = RunErrorCode.POST_TASK_REJECTED,
                message = "l4_start_game_post_rejected",
                currentDisplayGeneration = hooks.resolveDisplayGeneration(),
                extraEvidence = baseL4Evidence + ("l4StartGameOk" to "false"),
            )
            return L4StepOutcome.StopQueueAfterSettled(refreshedTasker, spec, settled)
        }
        if (hooks.isTerminated() || hooks.isAnyStopRequested(coordinator)) {
            lib.MaaTaskerPostStop(refreshedTasker)
        }
        val startStatus = try {
            lib.MaaTaskerWait(refreshedTasker, startTaskId)
        } finally {
            hooks.onAfterTaskWait(startGameSpec)
        }
        hooks.flushAgents()
        hooks.syncStopState(coordinator)
        if (hooks.isTerminated() || coordinator.isUserStopRequested()) {
            lib.MaaTaskerPostStop(refreshedTasker)
            val settled = coordinator.settleExecutedTask(
                task = spec,
                frameworkStatus = MaaStatus.CANCELLED,
                receipt = null,
                currentDisplayGeneration = hooks.resolveDisplayGeneration(),
                extraEvidence = baseL4Evidence,
            )
            return L4StepOutcome.StopQueueAfterSettled(refreshedTasker, spec, settled)
        }

        val startReceipt = resultChannel.readReceipt(
            executionId = coordinator.executionId,
            taskInstanceId = startGameSpec.taskInstanceId,
            taskAttempt = 1,
            resultFile = startResultFile,
            awaitIfMissing = hasAgents,
            maxWaitMs = receiptWaitMs,
        )
        val afterStartGen = hooks.resolveDisplayGeneration()
        val validStartReceipt = coordinator.isValidatedReceipt(
            receipt = startReceipt,
            expectedTaskInstanceId = startGameSpec.taskInstanceId,
            expectedTaskAttempt = 1,
            expectedDisplayGeneration = afterStartGen,
        )
        val startDetail = listOfNotNull(
            validStartReceipt?.errorCode,
            validStartReceipt?.detail,
            validStartReceipt?.message,
        ).filter(String::isNotBlank).joinToString(" ").ifBlank { null }
        val startSensitive = AppRelaunchRecoveryGuard.isSensitiveGuardDetail(startDetail, validStartReceipt?.lastStage)
        val startDisplayOk = !coordinator.strictDisplayGeneration ||
            (afterStartGen > 0L && afterStartGen == coordinator.currentFrozenDisplayGeneration)
        val confirmedStartReceipt = validStartReceipt?.takeIf {
            !startSensitive &&
                startDisplayOk &&
                startStatus == MaaStatus.SUCCEEDED &&
                it.success &&
                it.worldReady
        }

        if (confirmedStartReceipt == null) {
            if (startStatus == MaaStatus.CANCELLED || lib.MaaTaskerStopping(refreshedTasker).toInt() != 0) {
                MaaNativeHelpers.awaitTaskerStopped(lib = lib, handle = refreshedTasker)
            }
            val failCode = when {
                startSensitive -> validStartReceipt?.errorCode?.takeIf(String::isNotBlank)
                    ?: RunErrorCode.RELAUNCH_RECOVERY_FAILED
                !startDisplayOk -> RunErrorCode.DISPLAY_GENERATION_STALE
                else -> validStartReceipt?.errorCode?.takeIf(String::isNotBlank)
                    ?: RunErrorCode.WORLD_HUD_TIMEOUT
            }
            val failMsg = when {
                startSensitive -> "l4_start_game_sensitive_guard_stopped"
                !startDisplayOk -> "l4_start_game_display_stale"
                else -> validStartReceipt?.detail?.takeIf(String::isNotBlank)
                    ?: validStartReceipt?.message?.takeIf(String::isNotBlank)
                    ?: "l4_start_game_failed"
            }
            hooks.logWarn(
                "$logTag: L4 PetitStartGame recovery failed " +
                    "(sensitive=$startSensitive, status=${RunDispatchCoordinator.statusText(startStatus)}, code=$failCode); " +
                    "stopping queue immediately without second relaunch",
            )
            val settled = coordinator.settleL4RecoveryFailed(
                task = spec,
                errorCode = failCode,
                message = failMsg,
                currentDisplayGeneration = afterStartGen,
                extraEvidence = baseL4Evidence + mapOf(
                    "l4StartGameOk" to "false",
                    "l4StartGameSensitive" to startSensitive.toString(),
                ),
            )
            return L4StepOutcome.StopQueueAfterSettled(refreshedTasker, spec, settled)
        }

        coordinator.confirmWorldReadyAfterL4Recovery(afterStartGen)
        val recoveredEvidence = baseL4Evidence + mapOf(
            "l4StartGameOk" to "true",
            "l4Recovered" to "true",
        )
        if (spec.providesWorldReady) {
            hooks.logInfo("$logTag: L4 relaunch + PetitStartGame confirmed main world for ${spec.taskName}")
            val settled = coordinator.settleL4RecoveredWorldProvider(
                task = spec,
                startGameReceipt = confirmedStartReceipt,
                currentDisplayGeneration = afterStartGen,
                extraEvidence = recoveredEvidence,
            )
            return L4StepOutcome.WorldProviderRecovered(refreshedTasker, spec, settled, recoveredEvidence)
        }

        return L4StepOutcome.ReadyToResumeTask(
            activeTasker = refreshedTasker,
            resumedDisplayGeneration = afterStartGen,
            evidence = recoveredEvidence,
        )
    }

    private fun buildTaskSpec(
        index: Int,
        item: SharedTaskQueueItem,
        coordinator: RunDispatchCoordinator,
    ): DispatchTaskSpec {
        val fallbackDep = PetitTaskDependencyRegistry.resolve(item.taskName, item.entry)
        return DispatchTaskSpec(
            index = index,
            taskName = item.taskName,
            entry = item.entry,
            taskInstanceId = coordinator.resolveTaskInstanceId(index, item.taskInstanceId, item.taskName),
            taskAttempt = item.taskAttempt.coerceAtLeast(1),
            providesWorldReady = item.providesWorldReady || fallbackDep.providesWorldReady,
            requiresWorldReady = item.requiresWorldReady || fallbackDep.requiresWorldReady,
            taskCategory = if (item.taskCategory != TaskCategory.BUSINESS) {
                item.taskCategory
            } else {
                fallbackDep.category
            },
        )
    }

    /** 执行实时零点击主世界探针；若探针期间检测到逻辑终结则返回 null 通知主循环立刻退出。 */
    private fun runLiveWorldProbe(
        lib: MaaFrameworkLibrary,
        currentTasker: Pointer,
        spec: DispatchTaskSpec,
        coordinator: RunDispatchCoordinator,
        resultChannel: AgentResultChannel,
        hasAgents: Boolean,
        receiptWaitMs: Long,
        hooks: SharedTaskQueueHooks,
    ): DispatchDecision? {
        val probeInstanceId = "${coordinator.executionId}:world_probe:${spec.index}"
        val preProbeGen = hooks.resolveDisplayGeneration()
        val resultFile = resultChannel.prepareForTask(
            executionId = coordinator.executionId,
            taskInstanceId = probeInstanceId,
            taskAttempt = 1,
            displayGeneration = preProbeGen,
            taskName = WORLD_PROBE_ENTRY,
            entry = WORLD_PROBE_ENTRY,
        )
        val probeId = lib.MaaTaskerPostTask(currentTasker, WORLD_PROBE_ENTRY, WORLD_PROBE_OVERRIDE_JSON)
        if (probeId == INVALID_ID) {
            hooks.syncStopState(coordinator)
            return coordinator.recordLiveWorldProbeResult(
                task = spec,
                probeTaskInstanceId = probeInstanceId,
                frameworkStatus = MaaStatus.FAILED,
                receipt = null,
                currentDisplayGeneration = hooks.resolveDisplayGeneration(),
            )
        }
        if (hooks.isTerminated() || hooks.isAnyStopRequested(coordinator)) {
            lib.MaaTaskerPostStop(currentTasker)
        }
        val probeStatus = lib.MaaTaskerWait(currentTasker, probeId)
        hooks.flushAgents()
        if (hooks.isTerminated()) {
            hooks.releaseTouchesSafely(coordinator)
            lib.MaaTaskerPostStop(currentTasker)
            return null
        }
        hooks.syncStopState(coordinator)
        val probeReceipt = resultChannel.readReceipt(
            executionId = coordinator.executionId,
            taskInstanceId = probeInstanceId,
            taskAttempt = 1,
            resultFile = resultFile,
            awaitIfMissing = hasAgents,
            maxWaitMs = receiptWaitMs,
        )
        if (hooks.isTerminated()) {
            hooks.releaseTouchesSafely(coordinator)
            lib.MaaTaskerPostStop(currentTasker)
            return null
        }
        hooks.syncStopState(coordinator)
        return coordinator.recordLiveWorldProbeResult(
            task = spec,
            probeTaskInstanceId = probeInstanceId,
            frameworkStatus = probeStatus,
            receipt = probeReceipt,
            currentDisplayGeneration = hooks.resolveDisplayGeneration(),
        )
    }
}
