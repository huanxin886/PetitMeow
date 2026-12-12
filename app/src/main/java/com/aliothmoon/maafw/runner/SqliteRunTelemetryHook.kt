package com.aliothmoon.maafw.runner

import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogLevel
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger

/**
 * Records the SHA-256 stamped PI V2 merged `pipelineOverrides` for every active task into the
 * `:app` single-writer SQLite WAL store before dispatch, and logs the final run outcome on release.
 */
class SqliteRunTelemetryHook(
    private val logStore: SingleWriterLogStore,
    private val clock: () -> Long = System::currentTimeMillis,
) : RunEnvHook {

    override val id: String = "sqlite-run-telemetry"
    override val anchor: Anchor = Anchor.BeforeDispatch
    override val order: Int = HookOrder.SESSION_LOG + 1
    override val gating: Boolean = false

    override suspend fun engage(ctx: RunContext): EngageResult {
        val startTs = clock()
        for (task in ctx.plan.tasks) {
            val stamp = PiPipelineDeepMerger.stampTaskOverride(
                sessionId = ctx.executionId,
                taskName = task.taskName,
                entryNode = task.entry,
                mergedOverrides = task.pipelineOverrides,
            )
            logStore.recordDispatchedStamp(stamp = stamp, timestampEpochMs = startTs)
        }
        return EngageResult.Engaged { reason ->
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
