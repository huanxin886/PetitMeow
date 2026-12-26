package com.aliothmoon.maafw.runner

import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogLevel
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore.Companion.MODULE_CONFIG_ACK
import io.github.huanxin886.petitmeow.core.logging.StructuredLogEvent
import io.github.huanxin886.petitmeow.core.pi.PiConfigAckMismatchException
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import io.github.huanxin886.petitmeow.core.pi.PiRunConfigStamp
import java.time.Instant
import java.util.concurrent.ConcurrentHashMap
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch

/**
 * 在派发前将 SHA-256 语义戳记写入 `:app` 单写者 SQLite WAL，并异步核验 C++ Agent 输出的
 * `@@PETIT:CONFIG_ACK@@` 回执（含请求值 / 归一化期望值 / 实际解析值三态留证、重复/错实例/乱序/超时处理）。
 *
 * 绝不在同步 Action 路径或 [engage] 中阻塞等待回执日志；超时检查通过可取消异步协程实现。
 */
class SqliteRunTelemetryHook(
    private val logStore: SingleWriterLogStore,
    private val scope: CoroutineScope = CoroutineScope(SupervisorJob() + Dispatchers.IO),
    private val clock: () -> Long = System::currentTimeMillis,
    /** 可选异步回执超时（ms）；生产 DI 注入 [DEFAULT_ACK_TIMEOUT_MS]，null 表示不启用主动超时熔断。 */
    private val ackTimeoutMs: Long? = null,
    /** 可选硬拒绝回调（如由编排层或测试监听并触发停机）。 */
    private val onHardReject: ((PiConfigAckEvent) -> Unit)? = null,
    /** 可选执行端口：传入后按各任务实际启动事件（Progress）分别武装 ACK 超时，避免前置长任务导致后续任务误报超时。 */
    private val runnerPort: RunnerPort? = null,
) : RunEnvHook {

    override val id: String = "sqlite-run-telemetry"
    override val anchor: Anchor = Anchor.BeforeDispatch
    override val order: Int = HookOrder.SESSION_LOG + 1
    override val gating: Boolean = false

    private val timeoutJobs = ConcurrentHashMap<String, Job>()
    private val eventCollectorJobs = ConcurrentHashMap<String, Job>()

    override suspend fun engage(ctx: RunContext): EngageResult {
        val startTs = clock()
        val stamps = RunPlanBuilder.buildTaskConfigStamps(
            sessionId = ctx.executionId,
            plan = ctx.plan,
        )
        for (stamp in stamps) {
            logStore.recordDispatchedStamp(
                stamp = stamp,
                timestampEpochMs = startTs,
                taskInstanceId = stamp.taskInstanceId.takeIf(String::isNotBlank),
            )
        }

        PiConfigAckBus.registerSessionV2(
            sessionId = ctx.executionId,
            stamps = stamps,
            onEvent = { event ->
                handleAckEvent(ctx.executionId, event)
            },
            onHardReject = onHardReject,
            onStampsSynced = { synced ->
                handleStampsSynced(ctx.executionId, synced)
            },
        )

        val timeout = ackTimeoutMs
        if (timeout != null && timeout > 0L) {
            val port = runnerPort
            if (port != null) {
                // 生产路径按真实事件生命周期管理 ACK 超时：
                // 1. 直连自定义动作任务在 Progress 到达时立即武装超时；
                // 2. 混合声明式前置入口任务（如 PetitRedeemCodes -> PetitRedeemCodes_RunLoop）仅在真正进入下游
                //    动作节点时武装超时，避免前置节点耗时或失败被抢先误报 CONFIG_ACK_TIMEOUT；
                // 3. 收到前置守卫中止、TaskFinished 或 ExecutionFinished 立即撤掉待触发超时并收口前置失败。
                eventCollectorJobs.remove(ctx.executionId)?.cancel()
                eventCollectorJobs[ctx.executionId] = scope.launch(start = CoroutineStart.UNDISPATCHED) {
                    var activeHybridStamp: PiRunConfigStamp? = null
                    port.events.collect { envelope ->
                        if (envelope.executionId != ctx.executionId) return@collect
                        when (val ev = envelope.event) {
                            is RunnerEvent.Progress -> {
                                val stamp = resolveStampForProgress(ctx.executionId, ev) ?: return@collect
                                if (!stamp.expectsAck || PiConfigAckBus.isAckSettled(ctx.executionId, stamp)) {
                                    activeHybridStamp = null
                                    return@collect
                                }
                                val actionNode = RunPlanBuilder.actionParamNodeForEntry(stamp.entryNode)
                                if (actionNode != stamp.entryNode) {
                                    activeHybridStamp = stamp
                                } else {
                                    activeHybridStamp = null
                                    armTimeoutFor(ctx.executionId, stamp, timeout)
                                }
                            }

                            is RunnerEvent.Callback -> {
                                val hybrid = activeHybridStamp ?: return@collect
                                val nodeName = PipelineNodeStatus.startingNodeNameOf(ev.message, ev.details) ?: return@collect
                                val expectedActionNode = RunPlanBuilder.actionParamNodeForEntry(hybrid.entryNode)
                                if (nodeName == expectedActionNode) {
                                    if (!PiConfigAckBus.isAckSettled(ctx.executionId, hybrid)) {
                                        armTimeoutFor(ctx.executionId, hybrid, timeout)
                                    }
                                } else if (isDeclarativePreconditionAbortNode(nodeName) &&
                                    !timeoutJobs.containsKey(timeoutKey(ctx.executionId, hybrid))
                                ) {
                                    PiConfigAckBus.markTaskEndedBeforeAction(ctx.executionId, hybrid)
                                    cancelTimeoutFor(ctx.executionId, hybrid)
                                    activeHybridStamp = null
                                }
                            }

                            is RunnerEvent.TaskFinished -> {
                                val stamp = resolveStampForTaskFinished(ctx.executionId, ev) ?: return@collect
                                cancelTimeoutFor(ctx.executionId, stamp)
                                if ((!ev.success || ev.cancelled) && !PiConfigAckBus.isAckSettled(ctx.executionId, stamp)) {
                                    PiConfigAckBus.markTaskEndedBeforeAction(ctx.executionId, stamp)
                                }
                                if (activeHybridStamp?.taskInstanceId == stamp.taskInstanceId &&
                                    activeHybridStamp?.sequence == stamp.sequence
                                ) {
                                    activeHybridStamp = null
                                }
                            }

                            is RunnerEvent.ExecutionFinished -> {
                                activeHybridStamp = null
                                cancelAllTimeouts(ctx.executionId)
                            }

                            else -> Unit
                        }
                    }
                }
            } else {
                // 未接 RunnerPort（精简单测）时沿用逐项串联计时，并在 syncSessionStamps 后自动重武装
                val firstExpected = PiConfigAckBus.currentStamps(ctx.executionId)
                    .firstOrNull { it.expectsAck && !PiConfigAckBus.isAckSettled(ctx.executionId, it) }
                if (firstExpected != null) {
                    armTimeoutFor(ctx.executionId, firstExpected, timeout)
                }
            }
        }

        return EngageResult.Engaged { reason ->
            eventCollectorJobs.remove(ctx.executionId)?.cancel()
            cancelAllTimeouts(ctx.executionId)
            PiConfigAckBus.unregisterSession(ctx.executionId)
            logStore.append(
                LogEvent(
                    timestampEpochMs = clock(),
                    sessionId = ctx.executionId,
                    taskId = "session.end",
                    module = "runner.lifecycle",
                    level = LogLevel.INFO,
                    message = "Run finished: ${reason::class.simpleName ?: "Unknown"}",
                ),
            )
        }
    }

    private fun handleStampsSynced(sessionId: String, synced: List<PiRunConfigStamp>) {
        // 有 RunnerPort 时由真实任务 Progress 触发武装，只需确保不留旧 timer
        if (runnerPort != null) return
        val timeout = ackTimeoutMs ?: return
        if (timeout <= 0L) return
        cancelAllTimeouts(sessionId)
        val firstUnsettled = synced.firstOrNull { it.expectsAck && !PiConfigAckBus.isAckSettled(sessionId, it) }
        if (firstUnsettled != null) {
            armTimeoutFor(sessionId, firstUnsettled, timeout)
        }
    }

    private fun resolveStampForProgress(sessionId: String, progress: RunnerEvent.Progress): PiRunConfigStamp? {
        val current = PiConfigAckBus.currentStamps(sessionId)
        val inst = progress.taskInstanceId.trim()
        if (inst.isNotEmpty()) {
            current.firstOrNull { it.taskInstanceId == inst }?.let { return it }
        }
        return current.firstOrNull { it.sequence == progress.completed + 1 }
    }

    private fun resolveStampForTaskFinished(sessionId: String, finished: RunnerEvent.TaskFinished): PiRunConfigStamp? {
        val current = PiConfigAckBus.currentStamps(sessionId)
        val inst = finished.taskInstanceId.trim()
        if (inst.isNotEmpty()) {
            current.firstOrNull { it.taskInstanceId == inst }?.let { return it }
        }
        return current.firstOrNull { it.sequence == finished.index + 1 }
    }

    private fun isDeclarativePreconditionAbortNode(nodeName: String): Boolean =
        nodeName == "PetitUi_AbortAfterGuard" || nodeName.endsWith("_NotInBazaar")

    private fun handleAckEvent(
        sessionId: String,
        event: PiConfigAckEvent,
    ) {
        when (event) {
            is PiConfigAckEvent.Verified -> {
                cancelTimeoutFor(sessionId, event.stamp)
                val timeout = ackTimeoutMs
                // 无 RunnerPort 的串联模式动态读取最新 stampedTasks（不被 engage 期旧闭包锁住）
                if (runnerPort == null && timeout != null && timeout > 0L) {
                    val latestStampedTasks = PiConfigAckBus.currentStamps(sessionId).filter { it.expectsAck }
                    val nextStamp = latestStampedTasks.firstOrNull {
                        it.sequence > event.stamp.sequence && !PiConfigAckBus.isAckSettled(sessionId, it)
                    }
                    if (nextStamp != null) {
                        armTimeoutFor(sessionId, nextStamp, timeout)
                    }
                }
                scope.launch {
                    val ts = clock()
                    try {
                        logStore.recordVerifiedConfigAck(
                            stamp = event.stamp,
                            ack = event.ack,
                            timestampEpochMs = ts,
                            taskInstanceId = event.stamp.taskInstanceId.takeIf(String::isNotBlank),
                        )
                        if (event.expectedSemanticJson.isNotBlank() || event.actualSemanticJson.isNotBlank()) {
                            recordThreeStateComparison(
                                sessionId = sessionId,
                                taskInstanceId = event.stamp.taskInstanceId.ifBlank { event.stamp.taskName },
                                eventName = "config_ack_three_state_verified",
                                outcome = EventOutcome.SUCCEEDED,
                                errorCode = null,
                                stamp = event.stamp,
                                requestedJson = event.requestedJson,
                                expectedJson = event.expectedSemanticJson,
                                actualJson = event.actualSemanticJson,
                                detail = event.ack.appliedSummary,
                                critical = false,
                                ts = ts,
                            )
                        }
                    } catch (mismatch: PiConfigAckMismatchException) {
                        logFailureEvent(
                            sessionId = sessionId,
                            taskId = event.stamp.taskInstanceId.ifBlank { event.ack.taskName },
                            errorCode = mismatch.errorCode,
                            message = mismatch.message ?: "PI V2 ConfigAck verification failed",
                            configHash = event.ack.appliedConfigHash,
                            evidence = mapOf(
                                "requested" to event.requestedJson,
                                "expected" to event.expectedSemanticJson,
                                "actual" to event.actualSemanticJson,
                            ),
                            critical = true,
                        )
                    }
                }
            }

            is PiConfigAckEvent.Duplicate -> {
                val level = if (event.conflicting) LogLevel.ERROR else LogLevel.WARN
                scope.launch {
                    val ts = clock()
                    logStore.append(
                        LogEvent(
                            timestampEpochMs = ts,
                            sessionId = sessionId,
                            taskId = event.stamp.taskInstanceId.ifBlank { event.stamp.taskName },
                            module = MODULE_CONFIG_ACK,
                            level = level,
                            message = "[${event.errorCode}] ${event.reason}",
                            configHash = event.ack.semanticHash.ifBlank { event.ack.appliedConfigHash },
                        ),
                    )
                    logStore.appendStructured(
                        StructuredLogEvent(
                            appSessionId = logStore.appSessionId,
                            executionId = sessionId,
                            taskInstanceId = event.stamp.taskInstanceId.ifBlank { event.stamp.taskName },
                            eventId = "cfg-dup-$sessionId-${event.stamp.sequence}-$ts",
                            source = MODULE_CONFIG_ACK,
                            wallTime = Instant.ofEpochMilli(ts).toString(),
                            wallTimeEpochMs = ts,
                            stage = "config",
                            event = if (event.conflicting) "config_ack_duplicate_conflict" else "config_ack_duplicate",
                            outcome = if (event.conflicting) EventOutcome.FAILED else EventOutcome.SKIPPED,
                            errorCode = event.errorCode,
                            evidence = mapOf(
                                "sequence" to event.stamp.sequence.toString(),
                                "conflicting" to event.conflicting.toString(),
                                "reason" to event.reason,
                            ),
                            critical = event.conflicting,
                        ),
                    )
                }
            }

            is PiConfigAckEvent.Rejected -> {
                cancelTimeoutFor(sessionId, event.stamp)
                scope.launch {
                    val ts = clock()
                    logFailureEvent(
                        sessionId = sessionId,
                        taskId = event.stamp.taskInstanceId.ifBlank { event.ack.taskName },
                        errorCode = event.errorCode,
                        message = "[${event.errorCode}] ${event.reason}",
                        configHash = event.ack.semanticHash.ifBlank { event.ack.appliedConfigHash },
                        evidence = mapOf(
                            "action" to event.stamp.action,
                            "sequence" to event.stamp.sequence.toString(),
                            "requested" to event.requestedJson,
                            "expected" to event.expectedSemanticJson,
                            "actual" to event.actualSemanticJson,
                            "reason" to event.reason,
                        ),
                        critical = true,
                        ts = ts,
                    )
                }
            }

            is PiConfigAckEvent.WrongInstance -> {
                scope.launch {
                    logFailureEvent(
                        sessionId = sessionId,
                        taskId = event.ack.taskInstanceId.ifBlank { event.ack.taskName.ifBlank { "unknown" } },
                        errorCode = event.errorCode,
                        message = "[${event.errorCode}] ${event.reason}",
                        configHash = event.ack.semanticHash.ifBlank { event.ack.appliedConfigHash },
                        evidence = mapOf(
                            "ackSessionId" to event.ack.sessionId,
                            "ackTaskInstanceId" to event.ack.taskInstanceId,
                            "ackAction" to event.ack.action,
                            "ackSequence" to event.ack.sequence.toString(),
                            "reason" to event.reason,
                        ),
                        critical = true,
                    )
                }
            }

            is PiConfigAckEvent.OutOfOrder -> {
                scope.launch {
                    val ts = clock()
                    val level = if (event.stale) LogLevel.WARN else LogLevel.ERROR
                    logStore.append(
                        LogEvent(
                            timestampEpochMs = ts,
                            sessionId = sessionId,
                            taskId = event.ack.taskInstanceId.ifBlank { event.ack.taskName },
                            module = MODULE_CONFIG_ACK,
                            level = level,
                            message = "[${event.errorCode}] ${event.reason}",
                            configHash = event.ack.semanticHash.ifBlank { event.ack.appliedConfigHash },
                        ),
                    )
                    logStore.appendStructured(
                        StructuredLogEvent(
                            appSessionId = logStore.appSessionId,
                            executionId = sessionId,
                            taskInstanceId = event.ack.taskInstanceId.ifBlank { event.ack.taskName },
                            eventId = "cfg-ooo-$sessionId-${event.ack.sequence}-$ts",
                            source = MODULE_CONFIG_ACK,
                            wallTime = Instant.ofEpochMilli(ts).toString(),
                            wallTimeEpochMs = ts,
                            stage = "config",
                            event = "config_ack_out_of_order",
                            outcome = if (event.stale) EventOutcome.SKIPPED else EventOutcome.FAILED,
                            errorCode = event.errorCode,
                            evidence = mapOf(
                                "expectedSequence" to event.expectedSequence.toString(),
                                "actualSequence" to event.ack.sequence.toString(),
                                "stale" to event.stale.toString(),
                                "reason" to event.reason,
                            ),
                            critical = !event.stale,
                        ),
                    )
                }
            }

            is PiConfigAckEvent.Malformed -> {
                scope.launch {
                    logFailureEvent(
                        sessionId = sessionId,
                        taskId = "config.ack",
                        errorCode = event.errorCode,
                        message = "[${event.errorCode}] ${event.reason}",
                        configHash = null,
                        evidence = mapOf("rawLine" to event.rawLine),
                        critical = true,
                    )
                }
            }

            is PiConfigAckEvent.Timeout -> {
                cancelTimeoutFor(sessionId, event.stamp)
                scope.launch {
                    logFailureEvent(
                        sessionId = sessionId,
                        taskId = event.stamp.taskInstanceId.ifBlank { event.stamp.taskName },
                        errorCode = event.errorCode,
                        message = "[${event.errorCode}] ${event.reason}",
                        configHash = event.stamp.semanticHash.ifBlank { event.stamp.configHash },
                        evidence = mapOf(
                            "action" to event.stamp.action,
                            "sequence" to event.stamp.sequence.toString(),
                            "timeoutMs" to event.timeoutMs.toString(),
                            "expected" to event.stamp.expectedSemanticJson,
                        ),
                        critical = true,
                    )
                }
            }
        }
    }

    private suspend fun recordThreeStateComparison(
        sessionId: String,
        taskInstanceId: String,
        eventName: String,
        outcome: EventOutcome,
        errorCode: String?,
        stamp: PiRunConfigStamp,
        requestedJson: String,
        expectedJson: String,
        actualJson: String,
        detail: String,
        critical: Boolean,
        ts: Long,
    ) {
        logStore.appendStructured(
            StructuredLogEvent(
                appSessionId = logStore.appSessionId,
                executionId = sessionId,
                taskInstanceId = taskInstanceId,
                eventId = "cfg-3state-$sessionId-$taskInstanceId-${stamp.sequence}-$ts",
                source = MODULE_CONFIG_ACK,
                wallTime = Instant.ofEpochMilli(ts).toString(),
                wallTimeEpochMs = ts,
                stage = "config",
                event = eventName,
                outcome = outcome,
                errorCode = errorCode,
                configHash = stamp.semanticHash.ifBlank { stamp.configHash },
                evidence = mapOf(
                    "action" to stamp.action,
                    "sequence" to stamp.sequence.toString(),
                    "requested" to requestedJson,
                    "expected" to expectedJson,
                    "actual" to actualJson,
                    "summary" to detail,
                ),
                critical = critical,
            ),
        )
    }

    private suspend fun logFailureEvent(
        sessionId: String,
        taskId: String,
        errorCode: String,
        message: String,
        configHash: String?,
        evidence: Map<String, String>,
        critical: Boolean,
        ts: Long = clock(),
    ) {
        logStore.append(
            LogEvent(
                timestampEpochMs = ts,
                sessionId = sessionId,
                taskId = taskId,
                module = MODULE_CONFIG_ACK,
                level = LogLevel.ERROR,
                message = message,
                configHash = configHash.orEmpty(),
            ),
        )
        logStore.appendStructured(
            StructuredLogEvent(
                appSessionId = logStore.appSessionId,
                executionId = sessionId,
                taskInstanceId = taskId,
                eventId = "cfg-err-$sessionId-$taskId-$errorCode-$ts",
                source = MODULE_CONFIG_ACK,
                wallTime = Instant.ofEpochMilli(ts).toString(),
                wallTimeEpochMs = ts,
                stage = "config",
                event = "config_ack_rejected",
                outcome = EventOutcome.FAILED,
                errorCode = errorCode,
                configHash = configHash,
                evidence = evidence,
                critical = critical,
            ),
        )
    }

    private fun timeoutKey(sessionId: String, stamp: PiRunConfigStamp): String =
        "$sessionId|${stamp.taskInstanceId}|${stamp.sequence}"

    private fun armTimeoutFor(sessionId: String, stamp: PiRunConfigStamp, timeoutMs: Long) {
        val key = timeoutKey(sessionId, stamp)
        timeoutJobs.remove(key)?.cancel()
        timeoutJobs[key] = scope.launch {
            delay(timeoutMs)
            PiConfigAckBus.reportTimeoutIfUnsettled(sessionId, stamp, timeoutMs)
        }
    }

    private fun cancelTimeoutFor(sessionId: String, stamp: PiRunConfigStamp) {
        timeoutJobs.remove(timeoutKey(sessionId, stamp))?.cancel()
    }

    private fun cancelAllTimeouts(sessionId: String) {
        val prefix = "$sessionId|"
        val iterator = timeoutJobs.entries.iterator()
        while (iterator.hasNext()) {
            val entry = iterator.next()
            if (entry.key.startsWith(prefix)) {
                entry.value.cancel()
                iterator.remove()
            }
        }
    }

    companion object {
        /** 生产默认单任务配置回执超时（从任务起跑起算，覆盖冷启与首次模型初始化）。 */
        const val DEFAULT_ACK_TIMEOUT_MS: Long = 30_000L
    }
}
