package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.log.DeviceRuntimeMetricsSnapshot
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
import com.aliothmoon.maafw.util.long
import com.aliothmoon.maafw.util.parseJsonObject
import com.aliothmoon.maafw.util.string
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_EVENT_NAMES
import io.github.huanxin886.petitmeow.core.logging.OpTimingAggregator
import io.github.huanxin886.petitmeow.core.logging.SafeTelemetryTimingSummary
import io.github.huanxin886.petitmeow.core.logging.TraceContext
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.doubleOrNull

/** 原生 Pipeline 回调待结账的计时起点。 */
internal data class PendingNativeOp(
    val name: String,
    val startNs: Long,
)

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

    // 收到 C++ Agent 结构化耗时事件后置 true，关闭原生回调采样避免跨源双计。
    var hasAgentOpTiming: Boolean = false
    val pendingRecoStartNs = LinkedHashMap<Long, PendingNativeOp>()
    val pendingActionStartNs = LinkedHashMap<Long, PendingNativeOp>()
    val pendingWaitFreezesStartNs = LinkedHashMap<Long, PendingNativeOp>()
    val pendingNodeStartNs = LinkedHashMap<Long, PendingNativeOp>()
    var nativePipelineHitCount: Int = 0
    var nativeNodeCount: Int = 0

    fun clearPendingNativeTimers() {
        pendingRecoStartNs.clear()
        pendingActionStartNs.clear()
        pendingWaitFreezesStartNs.clear()
        pendingNodeStartNs.clear()
    }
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
    val preset: String = "",
    var traceId: String? = null,
    var spanId: String? = null,
) {
    var activeTask: LocalTaskState? = null
    var lastIndex = -1
    var lastAttempt = 0
    var cachedRunTags: Map<String, String> = emptyMap()
    var cachedDisplayHealth: DisplayHealthRawSnapshot? = null
    var displayHealthUpdatedByEvent: Boolean = false
    val completedTasks = mutableListOf<RunTaskDiagnostic>()
    val recentLogs = ArrayDeque<String>()
    val stderrTail = ArrayDeque<String>()
    val agentDiagTail = ArrayDeque<String>()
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
    val preset: String = "",
    val inferenceEp: String? = null,
    val displayHealth: DisplayHealthRawSnapshot? = null,
    val endDeviceMetrics: DeviceRuntimeMetricsSnapshot? = null,
    val fallbackDeviceMetrics: DeviceRuntimeMetricsSnapshot? = null,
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
            val clean = AgentDiagTailFilter.stripAnsi(line).trim()
            if (clean.isNotEmpty()) {
                val isHeader = !event.fromStderr && AgentDiagTailFilter.isStartupHeaderLine(clean)
                if (isHeader || AgentDiagTailFilter.isDiagnosticLine(clean, event.fromStderr)) {
                    val stored = AgentDiagTailFilter.formatStoredLine(clean, event.fromStderr)
                    if (run.agentDiagTail.lastOrNull() != stored) {
                        appendLogLine(run.agentDiagTail, stored, AgentDiagTailBuffer.MAX_DIAG_LINES)
                    }
                    AgentDiagTailBus.record(run.runId, line, event.fromStderr)
                }
            }
            if (!event.fromStderr) {
                routeStdoutLine(run, line, metricsAccumulator)
            } else if (line.isNotBlank()) {
                appendLogLine(run.stderrTail, line, TelemetryController.MAX_STDERR_LINES)
            }
        }
    }

    /** 声明式 Pipeline 辅助薄叶子动作集合：严禁其附带协议行劫持外层原生任务的耗时遥测。 */
    private val LEAF_AUXILIARY_ACTIONS = setOf(
        "PetitGuardInterruptAction",
        "PetitMaskedInputAction",
    )

    private fun routeStdoutLine(
        run: LocalRunState,
        line: String,
        metricsAccumulator: LiveRunMetricsAccumulator,
    ) {
        if (isPetitMetricLine(line)) {
            val payload = parsePetitMetricLine(line) ?: return
            val eventName = payload.extras["event"]
            if (eventName != null && eventName in OP_TIMING_EVENT_NAMES) {
                val actionField = payload.extras["action"]?.trim()
                if (actionField != null && actionField in LEAF_AUXILIARY_ACTIONS) {
                    return
                }
                if (run.traceId == null) {
                    run.traceId = TraceContext.sanitizeTraceId(payload.extras["trace_id"])
                }
                if (run.spanId == null) {
                    run.spanId = TraceContext.sanitizeSpanId(payload.extras["span_id"])
                }
                val owner = run.activeTask ?: return
                if (!owner.acceptsOpTiming(run.runId, payload)) return
                if (consumeOpTimingPayload(owner.opTimingAggregator, eventName, payload)) {
                    owner.hasAgentOpTiming = true
                    owner.clearPendingNativeTimers()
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
            val parsed = parseStructuredAgentLine(line)
            if (parsed != null) {
                appendLogLine(run.recentLogs, "[${parsed.kind.name}] ${parsed.text}", TelemetryController.MAX_RECENT_LOGS)
                if (parsed.kind == RunLogKind.Error) {
                    run.activeTask?.errorMessage = parsed.text
                }
            } else {
                val clean = AgentDiagTailFilter.stripAnsi(line).trim()
                if (AgentDiagTailFilter.isRecentLogWorthyDiagLine(clean)) {
                    appendLogLine(run.recentLogs, clean, TelemetryController.MAX_RECENT_LOGS)
                }
            }
        }
    }

    private const val MAX_PENDING_NATIVE_TIMERS = 128
    private const val MAX_TELEMETRY_TAG_LEN = 48
    private val LONG_DIGIT_RUN_RE = Regex("\\d{6,}")

    fun routeCallback(
        run: LocalRunState,
        message: String,
        details: String,
        metricsAccumulator: LiveRunMetricsAccumulator,
        nanoClock: () -> Long = System::nanoTime,
    ) {
        val task = run.activeTask ?: return
        when (message) {
            MaaMsg.NODE_PIPELINE_NODE_STARTING -> {
                task.stepCount++
                task.nativeNodeCount++
                metricsAccumulator.onStepIncrement()
                val detail = parseJsonObject(details) ?: return
                val nodeId = detail.long("node_id") ?: return
                if (!task.hasAgentOpTiming) {
                    val name = detail.string("name").orEmpty()
                    putBoundedTimer(task.pendingNodeStartNs, nodeId, PendingNativeOp(name, nanoClock()))
                }
            }

            MaaMsg.NODE_PIPELINE_NODE_SUCCEEDED,
            MaaMsg.NODE_PIPELINE_NODE_FAILED,
            MaaMsg.NODE_PIPELINE_NODE_CANCELLED,
            -> {
                val detail = parseJsonObject(details)
                if (message == MaaMsg.NODE_PIPELINE_NODE_SUCCEEDED) {
                    task.nativePipelineHitCount++
                }
                val nodeId = detail?.long("node_id")
                val pending = nodeId?.let(task.pendingNodeStartNs::remove)
                if (pending != null && !task.hasAgentOpTiming) {
                    val elapsedMs = elapsedMillis(pending.startNs, nanoClock())
                    val roundDelta = if (message == MaaMsg.NODE_PIPELINE_NODE_SUCCEEDED) 1 else 0
                    task.opTimingAggregator.recordNativePipelineElapsed(elapsedMs, roundDelta)
                    metricsAccumulator.recordNativePipelineElapsed(elapsedMs, roundDelta)
                }
                if (message == MaaMsg.NODE_PIPELINE_NODE_FAILED && detail != null) {
                    recordPipelineNodeFailure(run, task, detail)
                }
            }

            MaaMsg.NODE_RECOGNITION_STARTING -> {
                if (task.hasAgentOpTiming) return
                val detail = parseJsonObject(details) ?: return
                val recoId = detail.long("reco_id") ?: return
                val name = detail.string("name").orEmpty()
                putBoundedTimer(task.pendingRecoStartNs, recoId, PendingNativeOp(name, nanoClock()))
            }

            MaaMsg.NODE_RECOGNITION_SUCCEEDED,
            MaaMsg.NODE_RECOGNITION_FAILED,
            MaaMsg.NODE_RECOGNITION_CANCELLED,
            -> {
                val detail = parseJsonObject(details) ?: return
                val recoId = detail.long("reco_id") ?: return
                val pending = task.pendingRecoStartNs.remove(recoId) ?: return
                if (task.hasAgentOpTiming) return
                val name = detail.string("name") ?: pending.name
                val elapsedMs = elapsedMillis(pending.startNs, nanoClock())
                val cat = classifyRecognitionCategory(name)
                val tag = buildNativeTelemetryTag("reco_", name)
                val isError = message == MaaMsg.NODE_RECOGNITION_FAILED
                task.opTimingAggregator.recordOpSample(cat, tag, elapsedMs, isError = isError)
                metricsAccumulator.recordNativeOpSample(cat, tag, elapsedMs, isError = isError)
            }

            MaaMsg.NODE_ACTION_STARTING -> {
                if (task.hasAgentOpTiming) return
                val detail = parseJsonObject(details) ?: return
                val actionId = detail.long("action_id") ?: return
                val name = detail.string("name").orEmpty()
                if (isLegacyTaskWrapperNode(task, name)) return
                putBoundedTimer(task.pendingActionStartNs, actionId, PendingNativeOp(name, nanoClock()))
            }

            MaaMsg.NODE_ACTION_SUCCEEDED,
            MaaMsg.NODE_ACTION_FAILED,
            MaaMsg.NODE_ACTION_CANCELLED,
            -> {
                val detail = parseJsonObject(details) ?: return
                val actionId = detail.long("action_id") ?: return
                val pending = task.pendingActionStartNs.remove(actionId) ?: return
                if (task.hasAgentOpTiming) return
                val name = detail.string("name") ?: pending.name
                if (isLegacyTaskWrapperNode(task, name)) return
                val elapsedMs = elapsedMillis(pending.startNs, nanoClock())
                val cat = classifyActionCategory(name)
                val tag = buildNativeTelemetryTag("act_", name)
                val isError = message == MaaMsg.NODE_ACTION_FAILED
                task.opTimingAggregator.recordOpSample(cat, tag, elapsedMs, isError = isError)
                metricsAccumulator.recordNativeOpSample(cat, tag, elapsedMs, isError = isError)
            }

            MaaMsg.NODE_WAIT_FREEZES_STARTING -> {
                if (task.hasAgentOpTiming) return
                val detail = parseJsonObject(details) ?: return
                val wfId = detail.long("wf_id") ?: return
                val name = detail.string("name").orEmpty()
                putBoundedTimer(task.pendingWaitFreezesStartNs, wfId, PendingNativeOp(name, nanoClock()))
            }

            MaaMsg.NODE_WAIT_FREEZES_SUCCEEDED,
            MaaMsg.NODE_WAIT_FREEZES_FAILED,
            MaaMsg.NODE_WAIT_FREEZES_CANCELLED,
            -> {
                val detail = parseJsonObject(details) ?: return
                val wfId = detail.long("wf_id")
                val pending = wfId?.let(task.pendingWaitFreezesStartNs::remove)
                if (task.hasAgentOpTiming) return
                val explicitElapsed = detail.finiteNonNegDouble("elapsed")
                val elapsedMs = when {
                    explicitElapsed != null -> explicitElapsed
                    pending != null -> elapsedMillis(pending.startNs, nanoClock())
                    else -> return
                }
                val name = detail.string("name") ?: pending?.name.orEmpty()
                val tag = buildNativeTelemetryTag("wf_", name)
                val isError = message == MaaMsg.NODE_WAIT_FREEZES_FAILED
                task.opTimingAggregator.recordOpSample("sleep_wait", tag, elapsedMs, isError = isError)
                metricsAccumulator.recordNativeOpSample("sleep_wait", tag, elapsedMs, isError = isError)
            }
        }
    }

    private fun recordPipelineNodeFailure(
        run: LocalRunState,
        task: LocalTaskState,
        detail: JsonObject,
    ) {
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

    /** 跳过与任务名完全同名的旧单体长任务包装节点，避免与传统 C++ CustomAction 耗时双计。 */
    private fun isLegacyTaskWrapperNode(task: LocalTaskState, nodeName: String): Boolean =
        nodeName.isNotBlank() && nodeName == task.taskId

    internal fun classifyRecognitionCategory(nodeName: String): String = when {
        nodeName.contains("Guard", ignoreCase = true) ||
            nodeName.contains("DismissReward", ignoreCase = true) -> "guard_overlay"
        nodeName.contains("Phone", ignoreCase = true) -> "phone_menu"
        else -> "ocr"
    }

    internal fun classifyActionCategory(nodeName: String): String = when {
        nodeName.contains("Guard", ignoreCase = true) ||
            nodeName.contains("DismissReward", ignoreCase = true) -> "guard_overlay"
        nodeName.contains("Phone", ignoreCase = true) -> "phone_menu"
        nodeName.contains("Click", ignoreCase = true) ||
            nodeName.contains("Tap", ignoreCase = true) ||
            nodeName.contains("Swipe", ignoreCase = true) ||
            nodeName.contains("Scroll", ignoreCase = true) ||
            nodeName.contains("Drag", ignoreCase = true) ||
            nodeName.contains("Touch", ignoreCase = true) ||
            nodeName.contains("Input", ignoreCase = true) -> "touch"
        else -> "action"
    }

    /** 构造满足 `^[A-Za-z0-9_]{1,48}$` 且不含 6+ 连续数字的原生遥测安全标签。 */
    internal fun buildNativeTelemetryTag(prefix: String, nodeName: String): String {
        val body = sanitizeNodeTag(nodeName).ifEmpty { "node" }
        val combined = (prefix + body).take(MAX_TELEMETRY_TAG_LEN).trimEnd('_')
        return combined.ifEmpty { prefix.trimEnd('_').ifEmpty { "node" } }
    }

    internal fun sanitizeNodeTag(raw: String): String {
        val foldedDigits = LONG_DIGIT_RUN_RE.replace(raw.trim(), "n")
        val sb = StringBuilder(foldedDigits.length)
        var prevUnderscore = true
        for (ch in foldedDigits) {
            val isAsciiAlnum = ch in 'a'..'z' || ch in 'A'..'Z' || ch in '0'..'9'
            if (isAsciiAlnum) {
                sb.append(ch)
                prevUnderscore = false
            } else if (!prevUnderscore) {
                sb.append('_')
                prevUnderscore = true
            }
        }
        while (sb.isNotEmpty() && sb[sb.length - 1] == '_') {
            sb.deleteCharAt(sb.length - 1)
        }
        return sb.toString()
    }

    private fun putBoundedTimer(
        target: LinkedHashMap<Long, PendingNativeOp>,
        id: Long,
        entry: PendingNativeOp,
    ) {
        if (id !in target && target.size >= MAX_PENDING_NATIVE_TIMERS) {
            target.keys.firstOrNull()?.let(target::remove)
        }
        target[id] = entry
    }

    private fun elapsedMillis(startNs: Long, endNs: Long): Double {
        val deltaNs = endNs - startNs
        return if (deltaNs > 0L) deltaNs / 1_000_000.0 else 0.0
    }

    private fun JsonObject.finiteNonNegDouble(key: String): Double? =
        (this[key] as? JsonPrimitive)?.doubleOrNull?.takeIf { it.isFinite() && it >= 0.0 }

    fun appendLogLine(buffer: ArrayDeque<String>, line: String, limit: Int) {
        val clean = line.trim()
        if (clean.isEmpty()) return
        buffer.addLast(clean.take(500))
        while (buffer.size > limit) buffer.removeFirst()
    }
}
