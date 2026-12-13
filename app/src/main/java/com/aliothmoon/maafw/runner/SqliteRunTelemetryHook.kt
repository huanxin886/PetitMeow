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
    /** 可选异步回执超时（ms）；null 表示不启用主动超时熔断，生产与单测按需配置。 */
    private val ackTimeoutMs: Long? = null,
    /** 可选硬拒绝回调（如由编排层或测试监听并触发停机）。 */
    private val onHardReject: ((PiConfigAckEvent) -> Unit)? = null,
) : RunEnvHook {

    override val id: String = "sqlite-run-telemetry"
    override val anchor: Anchor = Anchor.BeforeDispatch
    override val order: Int = HookOrder.SESSION_LOG + 1
    override val gating: Boolean = false

    private val timeoutJobs = ConcurrentHashMap<String, Job>()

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
        val stampedTasks = stamps.filter { it.expectsAck }

        PiConfigAckBus.registerSessionV2(
            sessionId = ctx.executionId,
            stamps = stamps,
            onEvent = { event ->
                handleAckEvent(ctx.executionId, event, stampedTasks)
            },
            onHardReject = onHardReject,
        )

        // 仅对第一个待回执的自定义任务开启非阻塞异步超时守卫；该任务收到回执后再依次武装下一项，
        // 避免前置长耗时任务（如 300s 进游）导致后续任务误报超时，同时绝不阻塞 engage()。
        val timeout = ackTimeoutMs
        if (timeout != null && timeout > 0L && stampedTasks.isNotEmpty()) {
            armTimeoutFor(ctx.executionId, stampedTasks.first(), timeout)
        }

        return EngageResult.Engaged { reason ->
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

    private fun handleAckEvent(
        sessionId: String,
        event: PiConfigAckEvent,
        stampedTasks: List<PiRunConfigStamp>,
    ) {
        when (event) {
            is PiConfigAckEvent.Verified -> {
                cancelTimeoutFor(sessionId, event.stamp)
                val timeout = ackTimeoutMs
                if (timeout != null && timeout > 0L) {
                    val nextStamp = stampedTasks.firstOrNull {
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
}
