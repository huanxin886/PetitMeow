package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.maa.MaaMsg
import com.aliothmoon.maafw.runner.FpsStats
import com.aliothmoon.maafw.runner.LiveRunMetricsAccumulator
import com.aliothmoon.maafw.runner.MODEL_INFERENCE_SUMMARY_EVENT
import com.aliothmoon.maafw.runner.ParsedMetricPayload
import com.aliothmoon.maafw.runner.RunLogKind
import com.aliothmoon.maafw.runner.RunnerEvent
import com.aliothmoon.maafw.runner.SlidingFpsTracker
import com.aliothmoon.maafw.runner.consumeOpTimingPayload
import com.aliothmoon.maafw.runner.isModelEpMetricEvent
import com.aliothmoon.maafw.runner.isPetitMetricLine
import com.aliothmoon.maafw.runner.parsePetitMetricLine
import com.aliothmoon.maafw.runner.parseStructuredAgentLine
import com.aliothmoon.maafw.runner.toModelTimingEntry
import com.aliothmoon.maafw.util.parseJsonObject
import com.aliothmoon.maafw.util.string
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_EVENT_NAMES
import io.github.huanxin886.petitmeow.core.logging.OpTimingAggregator
import io.github.huanxin886.petitmeow.core.logging.SafeTelemetryTimingSummary
import io.github.huanxin886.petitmeow.core.logging.TraceContext
import kotlinx.serialization.json.JsonObject

/** 单次任务运行期本地诊断状态，由调用方持锁读写。 */
internal class LocalTaskState(
    val index: Int,
    val taskId: String,
    val instanceId: String,
    val attempt: Int,
    val label: String,
    val group: String,
    val startedAtMs: Long,
) {
    private var lastSequence = 0L

    fun accepts(runId: String, payload: ParsedMetricPayload): Boolean {
        val fields = payload.extras
        if (fields["event"]?.startsWith("route_") == true && payload.task != taskId) return false
        if (instanceId.isBlank()) return fields.keys.none { it.startsWith("metric_") }
        if (fields["metric_run"] != runId || fields["metric_instance"] != instanceId ||
            fields["metric_attempt"]?.toIntOrNull() != attempt
        ) return false
        val seq = fields["metric_seq"]?.toLongOrNull() ?: return false
        if (seq <= lastSequence) return false
        lastSequence = seq
        return true
    }

    fun acceptsOpTiming(runId: String, payload: ParsedMetricPayload): Boolean =
        OpTimingTelemetrySupport.acceptsOpTimingMetric(
            runId = runId,
            taskId = taskId,
            instanceId = instanceId,
            attempt = attempt,
            payload = payload,
            lastSequence = lastSequence,
            onAcceptedSequence = { lastSequence = it },
        )

    var stepCount: Int = 0
    var failureNode: String? = null
    var failureStage: String? = null
    var errorCode: String? = null
    var errorMessage: String? = null
    var repeatCount: Int? = null
    val fpsTracker = SlidingFpsTracker()
    val opTimingAggregator = OpTimingAggregator()
}

/** 单轮执行的本地诊断聚合态（含 traceId/spanId 透传与日志/stderr 环形尾缓存）。 */
internal class LocalRunState(
    val runId: String,
    val startedAtMs: Long,
    val backend: String,
    val displayMode: String,
    val resolution: String,
    val safeInsets: String,
    val inferenceEp: String,
    var traceId: String? = null,
    var spanId: String? = null,
) {
    var activeTask: LocalTaskState? = null
    var lastIndex = -1
    var lastAttempt = 0
    var cachedRunTags: Map<String, String> = emptyMap()
    val completedTasks = mutableListOf<RunTaskDiagnostic>()
    val recentLogs = ArrayDeque<String>()
    val stderrTail = ArrayDeque<String>()
}

/** 已终结任务的只读遥测快照，用于在锁外入队通道 1 上报。 */
internal data class FinalizedTaskSnapshot(
    val executionId: String,
    val index: Int,
    val attempt: Int,
    val taskId: String,
    val group: String,
    val startedAtMs: Long,
    val finishedAtMs: Long,
    val durationMs: Long,
    val stepCount: Int,
    val outcome: String,
    val stopReason: String,
    val errorCode: String?,
    val failureNode: String?,
    val failureStage: String?,
    val backend: String,
    val displayMode: String,
    val resolution: String,
    val fps: FpsStats,
    val timingSummary: SafeTelemetryTimingSummary? = null,
)

/** 单条运行事件经本地诊断处理后的输出（报告落盘、已终结任务、透传 tracer 的指标快照）。 */
internal data class DiagnosticsOutcome(
    val reportToPersist: RunDiagnosticReport? = null,
    val finalizedTasks: List<FinalizedTaskSnapshot> = emptyList(),
    val metricsForTracer: RunTelemetryMetrics? = null,
)

/**
 * 负责 Agent stdout/stderr 协议行解析、耗时与模型推理指标早拦截、普通指标路由及 MAA 节点回调归因。
 * 所有方法假定由调用方在统一的同步锁内串行调用。
 */
internal object TelemetryStdoutRouter {

    fun routeAgentOutput(
        run: LocalRunState,
        event: RunnerEvent.AgentOutput,
        metricsAccumulator: LiveRunMetricsAccumulator,
    ) {
        event.line.lineSequence().forEach { line ->
            if (!event.fromStderr) {
                routeStdoutLine(run, line, metricsAccumulator)
            } else if (line.isNotBlank()) {
                appendLogLine(run.stderrTail, line, TelemetryController.MAX_STDERR_LINES)
            }
        }
    }

    private fun routeStdoutLine(
        run: LocalRunState,
        line: String,
        metricsAccumulator: LiveRunMetricsAccumulator,
    ) {
        if (isPetitMetricLine(line)) {
            val payload = parsePetitMetricLine(line) ?: return
            val eventName = payload.extras["event"]
            if (eventName != null && eventName in OP_TIMING_EVENT_NAMES) {
                if (run.traceId == null) {
                    run.traceId = TraceContext.sanitizeTraceId(payload.extras["trace_id"])
                }
                if (run.spanId == null) {
                    run.spanId = TraceContext.sanitizeSpanId(payload.extras["span_id"])
                }
                val owner = run.activeTask ?: return
                if (!owner.acceptsOpTiming(run.runId, payload)) return
                if (consumeOpTimingPayload(owner.opTimingAggregator, eventName, payload)) {
                    metricsAccumulator.mergeMetric(payload)
                }
                return
            }
            if (eventName == MODEL_INFERENCE_SUMMARY_EVENT || isModelEpMetricEvent(payload)) {
                val explicitRunId = payload.extras["executionId"]
                    ?: payload.extras["execution_id"]
                    ?: payload.extras["metric_run"]
                if (!explicitRunId.isNullOrBlank() && explicitRunId != run.runId) {
                    return
                }
                if (eventName == MODEL_INFERENCE_SUMMARY_EVENT) {
                    val owner = run.activeTask
                    if (owner != null) {
                        if (!OpTimingTelemetrySupport.acceptsModelInferenceSummaryForTask(
                                runId = run.runId,
                                taskId = owner.taskId,
                                instanceId = owner.instanceId,
                                attempt = owner.attempt,
                                payload = payload,
                            )
                        ) {
                            return
                        }
                        payload.toModelTimingEntry()?.toSummary()
                            ?.let(owner.opTimingAggregator::recordModelInferenceSummary)
                    }
                }
                metricsAccumulator.mergeMetric(payload)
                return
            }
            val owner = run.activeTask ?: return
            if (!owner.accepts(run.runId, payload)) return
            payload.fps?.let(owner.fpsTracker::record)
            metricsAccumulator.mergeMetric(payload)
            metricsAccumulator.snapshot().errorCode?.let { owner.errorCode = it }
        } else {
            parseStructuredAgentLine(line)?.let { parsed ->
                appendLogLine(run.recentLogs, "[${parsed.kind.name}] ${parsed.text}", TelemetryController.MAX_RECENT_LOGS)
                if (parsed.kind == RunLogKind.Error) {
                    run.activeTask?.errorMessage = parsed.text
                }
            }
        }
    }

    fun routeCallback(
        run: LocalRunState,
        message: String,
        details: String,
        metricsAccumulator: LiveRunMetricsAccumulator,
    ) {
        val task = run.activeTask ?: return
        if (message == MaaMsg.NODE_PIPELINE_NODE_STARTING) {
            task.stepCount++
            metricsAccumulator.onStepIncrement()
        } else if (message == MaaMsg.NODE_PIPELINE_NODE_FAILED) {
            val detail = parseJsonObject(details) ?: return
            val searchNode = detail.string("name")
            val hitNode = (detail["node_details"] as? JsonObject)?.string("name")
            val node = hitNode ?: searchNode ?: return
            val stage = if (hitNode != null) "action" else "recognition"
            if (task.failureNode == null) {
                task.failureNode = node
                task.failureStage = stage
            }
            if (task.errorMessage == null) {
                task.errorMessage = "Node failed: $node ($stage)"
            }
            if (task.errorCode == null) {
                task.errorCode = if (stage == "action") "NODE_ACTION_FAILED" else "NODE_RECO_TIMEOUT"
            }
            appendLogLine(run.recentLogs, "NODE_FAILED $node ($stage)", TelemetryController.MAX_RECENT_LOGS)
        }
    }

    fun appendLogLine(buffer: ArrayDeque<String>, line: String, limit: Int) {
        val clean = line.trim()
        if (clean.isEmpty()) return
        buffer.addLast(clean.take(500))
        while (buffer.size > limit) buffer.removeFirst()
    }
}
