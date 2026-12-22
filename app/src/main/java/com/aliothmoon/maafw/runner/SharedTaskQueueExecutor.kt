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
}

/**
 * Android 双 Runner 共享任务队列执行引擎。
 *
 * 收敛 `MaaRunner.executeTaskQueue` 与 `LocalAccessibilityRunnerPort.executeTaskLoop` 的重复核心逻辑：
 * - 依赖门槛判定与实时主世界零点击探针（`RequireLiveWorldProbe`）
 * - 严格显示代次（`strictDisplayGeneration`）PostTask 前二次 fail-closed 核验
 * - AR-068 看门狗终结封口与 v6.0 停机竞态补发 `MaaTaskerPostStop`
 * - `QueueResilienceTracker` 连续失败熔断 / `continueOnFailure` 弹性续跑
 * - 业务失败 PostStop 与用户取消区分、停止态排空等待
 */
object SharedTaskQueueExecutor {

    const val INVALID_ID: Long = 0L
    const val WORLD_PROBE_ENTRY: String = "PetitStartGame"
    const val WORLD_PROBE_OVERRIDE_JSON: String =
        """[{"PetitStartGame":{"custom_action_param":{"probe_only":true,"timeout_s":3.0,"hud_confirm_frames":1}}}]"""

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
    ): RunSummaryWire {
        val executionId = coordinator.executionId
        var activeTasker = initialTasker
        val resilience = QueueResilienceTracker(resilienceConfig)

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
            val dispatchGen = hooks.resolveDisplayGeneration()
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

            val resultFile = resultChannel.prepareForTask(
                executionId = executionId,
                taskInstanceId = spec.taskInstanceId,
                taskAttempt = spec.taskAttempt,
                displayGeneration = dispatchGen,
                taskName = spec.taskName,
                entry = spec.entry,
            )

            val overrides = JsonArray(item.pipelineOverrides).toString()
            hooks.onBeforeTaskPost(spec, item)
            val taskId = lib.MaaTaskerPostTask(activeTasker, item.entry, overrides)
            if (taskId == INVALID_ID) {
                hooks.onAfterTaskWait(spec)
                if (hooks.isTerminated()) {
                    hooks.releaseTouchesSafely(coordinator)
                    lib.MaaTaskerPostStop(activeTasker)
                    break
                }
                hooks.syncStopState(coordinator)
                val settled = coordinator.settlePostTaskRejected(spec, hooks.resolveDisplayGeneration())
                if (settled.needTouchCleanup) {
                    hooks.releaseTouchesSafely(coordinator)
                }
                hooks.onTaskSettled(spec, item, settled.outcome)
                if (settled.haltRemainingTasks || lib.MaaTaskerStopping(activeTasker).toInt() != 0) {
                    break
                }
                continue
            }

            // v6.0 停机竞态防护：停机请求若落在前置检查与 PostTask 之间，空闲 Tasker 已结束旧停机，补发 PostStop
            if (hooks.isTerminated() || hooks.isAnyStopRequested(coordinator)) {
                lib.MaaTaskerPostStop(activeTasker)
            }

            val status = try {
                lib.MaaTaskerWait(activeTasker, taskId)
            } finally {
                hooks.onAfterTaskWait(spec)
            }
            hooks.flushAgents()
            if (hooks.isTerminated()) {
                hooks.releaseTouchesSafely(coordinator)
                lib.MaaTaskerPostStop(activeTasker)
                break
            }
            hooks.syncStopState(coordinator)

            val receipt = resultChannel.readReceipt(
                executionId = executionId,
                taskInstanceId = spec.taskInstanceId,
                taskAttempt = spec.taskAttempt,
                resultFile = resultFile,
                awaitIfMissing = hasAgents,
                maxWaitMs = if (spec.providesWorldReady) {
                    receiptWaitMs
                } else {
                    minOf(receiptWaitMs, AgentResultChannel.DEFAULT_NON_WORLD_RECEIPT_WAIT_MS)
                },
            )

            val settled = coordinator.settleExecutedTask(
                task = spec,
                frameworkStatus = status,
                receipt = receipt,
                currentDisplayGeneration = hooks.resolveDisplayGeneration(),
            )
            if (settled.needTouchCleanup) {
                hooks.releaseTouchesSafely(coordinator)
            }
            hooks.onTaskSettled(spec, item, settled.outcome)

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
                    break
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
                        break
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
                    break
                }
            }
        }

        return coordinator.buildRunSummary(
            currentDisplayGeneration = hooks.resolveDisplayGeneration(),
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
