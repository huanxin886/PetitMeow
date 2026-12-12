package com.aliothmoon.maafw.runner

import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogLevel
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore.Companion.MODULE_CONFIG_ACK
import io.github.huanxin886.petitmeow.core.pi.PiConfigAckMismatchException
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import io.github.huanxin886.petitmeow.core.pi.PiRunConfigStamp
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch

/**
 * Records the SHA-256 stamped PI V2 merged `pipelineOverrides` for every active task into the
 * `:app` single-writer SQLite WAL store before dispatch, verifies live `@@PETIT:CONFIG_ACK@@`
 * lines emitted by the C++ agent, and logs the final run outcome on release.
 */
class SqliteRunTelemetryHook(
    private val logStore: SingleWriterLogStore,
    private val scope: CoroutineScope = CoroutineScope(SupervisorJob() + Dispatchers.IO),
    private val clock: () -> Long = System::currentTimeMillis,
) : RunEnvHook {

    override val id: String = "sqlite-run-telemetry"
    override val anchor: Anchor = Anchor.BeforeDispatch
    override val order: Int = HookOrder.SESSION_LOG + 1
    override val gating: Boolean = false

    override suspend fun engage(ctx: RunContext): EngageResult {
        val startTs = clock()
        val stamps = mutableListOf<PiRunConfigStamp>()
        for (task in ctx.plan.tasks) {
            val stamp = PiPipelineDeepMerger.stampTaskOverride(
                sessionId = ctx.executionId,
                taskName = task.taskName,
                entryNode = task.entry,
                mergedOverrides = task.pipelineOverrides,
            )
            stamps += stamp
            logStore.recordDispatchedStamp(stamp = stamp, timestampEpochMs = startTs)
        }
        PiConfigAckBus.registerSession(
            sessionId = ctx.executionId,
            stamps = stamps,
            onAck = { stamp, ack ->
                scope.launch {
                    try {
                        logStore.recordVerifiedConfigAck(
                            stamp = stamp,
                            ack = ack,
                            timestampEpochMs = clock(),
                        )
                    } catch (mismatch: PiConfigAckMismatchException) {
                        logStore.append(
                            LogEvent(
                                timestampEpochMs = clock(),
                                sessionId = ctx.executionId,
                                taskId = ack.taskName,
                                module = MODULE_CONFIG_ACK,
                                level = LogLevel.ERROR,
                                message = mismatch.message ?: "PI V2 ConfigAck verification failed",
                                configHash = ack.appliedConfigHash,
                            ),
                        )
                    }
                }
            },
        )
        return EngageResult.Engaged { reason ->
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
}
