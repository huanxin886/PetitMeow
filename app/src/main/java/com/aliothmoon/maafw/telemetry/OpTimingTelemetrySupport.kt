package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import io.github.huanxin886.petitmeow.core.logging.FishingFunnelSummary
import io.github.huanxin886.petitmeow.core.logging.ModelTimingSummary
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_ORDER
import io.github.huanxin886.petitmeow.core.logging.OpTimingEntry
import io.github.huanxin886.petitmeow.core.logging.RoundTimingSnapshot
import java.util.Locale

/**
 * 耗时与推理观测指标的归属隔离、脱敏净化与文本表导出辅助。
 * 独立拆出以控制 `TelemetryController.kt` 与 `RunDiagnosticsStore.kt` 体积。
 */
internal object OpTimingTelemetrySupport {

    /**
     * 按 `(runId, taskInstanceId, attempt)` 与单调 `metric_seq` 严格校验 `round_metrics` / `task_timing` /
     * `fishing_funnel_summary` 归属，防止迟到或跨尝试批次污染当前活跃任务。
     */
    fun acceptsOpTimingMetric(
        runId: String,
        taskId: String,
        instanceId: String,
        attempt: Int,
        payload: ParsedMetricPayload,
        lastSequence: Long,
        onAcceptedSequence: (Long) -> Unit,
    ): Boolean {
        val fields = payload.extras
        val explicitRun = fields["metric_run"] ?: fields["execution_id"] ?: fields["executionId"]
        val explicitInstance = fields["metric_instance"] ?: fields["task_instance_id"] ?: fields["taskInstanceId"]
        val explicitAttemptStr = fields["metric_attempt"] ?: fields["task_attempt"] ?: fields["taskAttempt"]
        val explicitSeqStr = fields["metric_seq"]

        if (instanceId.isBlank()) {
            if (fields.keys.any { it.startsWith("metric_") }) return false
            if (!explicitRun.isNullOrBlank() && explicitRun != runId) return false
            if (!explicitInstance.isNullOrBlank()) return false
            if (!explicitAttemptStr.isNullOrBlank() && explicitAttemptStr.toIntOrNull() != attempt) return false
            if (!payload.task.isNullOrBlank() && payload.task != taskId && fields["action"] != taskId) return false
            return true
        }
        if (explicitRun != runId || explicitInstance != instanceId || explicitAttemptStr?.toIntOrNull() != attempt) {
            return false
        }
        val seq = explicitSeqStr?.toLongOrNull() ?: return false
        if (seq <= lastSequence) return false
        onAcceptedSequence(seq)
        return true
    }

    /** 判断 `model_inference_summary` 是否归属于当前活跃任务，避免跨任务串写模型分桶。 */
    fun acceptsModelInferenceSummaryForTask(
        runId: String,
        taskId: String,
        instanceId: String,
        attempt: Int,
        payload: ParsedMetricPayload,
    ): Boolean {
        val fields = payload.extras
        val explicitRun = fields["metric_run"] ?: fields["execution_id"] ?: fields["executionId"]
        if (!explicitRun.isNullOrBlank() && explicitRun != runId) return false
        val explicitInstance = fields["metric_instance"] ?: fields["task_instance_id"] ?: fields["taskInstanceId"]
        if (!explicitInstance.isNullOrBlank() && instanceId.isNotBlank() && explicitInstance != instanceId) return false
        val explicitAttempt = fields["metric_attempt"]?.toIntOrNull()
            ?: fields["task_attempt"]?.toIntOrNull()
            ?: fields["taskAttempt"]?.toIntOrNull()
        if (explicitAttempt != null && explicitAttempt != attempt) return false
        if (explicitInstance.isNullOrBlank()) {
            val declaredTask = payload.task?.trim().orEmpty()
            val declaredAction = fields["action"]?.trim().orEmpty()
            if (declaredTask.isNotEmpty() && declaredTask != taskId && declaredAction != taskId) {
                return false
            }
        }
        return true
    }

    /** 对任务诊断中的操作耗时、模型分桶、慢轮与钓鱼漏斗文本字段统一执行外发/本地脱敏。 */
    fun scrubTaskTimingFields(
        task: RunTaskDiagnostic,
        dynamicSecrets: Collection<String>,
    ): RunTaskDiagnostic {
        if (task.opTimings.isEmpty() &&
            task.modelTimings.isEmpty() &&
            task.slowRounds.isEmpty() &&
            task.fishingFunnel == null
        ) {
            return task
        }
        fun scrubEntry(op: OpTimingEntry): OpTimingEntry = op.copy(
            tag = TelemetryScrubber.scrubText(op.tag, dynamicSecrets),
            ep = op.ep?.let { TelemetryScrubber.scrubText(it, dynamicSecrets) },
        )
        fun scrubModel(m: ModelTimingSummary): ModelTimingSummary = m.copy(
            task = TelemetryScrubber.scrubText(m.task, dynamicSecrets),
            action = TelemetryScrubber.scrubText(m.action, dynamicSecrets),
            model = TelemetryScrubber.scrubText(m.model, dynamicSecrets),
            ep = m.ep?.let { TelemetryScrubber.scrubText(it, dynamicSecrets) },
            fallbackReason = m.fallbackReason?.let { TelemetryScrubber.scrubText(it, dynamicSecrets) },
        )
        fun scrubRound(r: RoundTimingSnapshot): RoundTimingSnapshot = r.copy(
            task = TelemetryScrubber.scrubText(r.task, dynamicSecrets),
            domain = TelemetryScrubber.scrubText(r.domain, dynamicSecrets),
            ops = r.ops.map(::scrubEntry),
        )
        fun scrubFunnel(f: FishingFunnelSummary): FishingFunnelSummary = f.copy(
            task = TelemetryScrubber.scrubText(f.task, dynamicSecrets),
        )
        return task.copy(
            opTimings = task.opTimings.map(::scrubEntry),
            modelTimings = task.modelTimings.map(::scrubModel),
            slowRounds = task.slowRounds.map(::scrubRound),
            fishingFunnel = task.fishingFunnel?.let(::scrubFunnel),
        )
    }

    /**
     * 在脱敏诊断纯文本导出中追加每项操作耗时剖析表（按 `excl_ms` 占比排序）、慢轮明细、
     * 模型推理分桶耗时表与钓鱼漏斗统计（保持纯英文键控格式，遵守源码 i18n 门禁）。
     */
    fun appendTaskTimingTables(sb: StringBuilder, task: RunTaskDiagnostic) {
        if (task.totalRounds > 0 || task.slowRounds.isNotEmpty()) {
            sb.append("  rounds: total=").append(task.totalRounds)
                .append(" slow=").append(task.slowRounds.size)
                .append('\n')
        }
        if (task.opTimings.isNotEmpty()) {
            val sorted = task.opTimings.sortedWith(OP_TIMING_ORDER)
            val totalExcl = sorted.sumOf { if (it.exclMs.isFinite() && it.exclMs > 0.0) it.exclMs else 0.0 }
            sb.append("  op_timings (by excl_ms share):\n")
            for (op in sorted) {
                val safeExcl = if (op.exclMs.isFinite() && op.exclMs > 0.0) op.exclMs else 0.0
                val sharePct = if (totalExcl.isFinite() && totalExcl > 0.0) safeExcl * 100.0 / totalExcl else 0.0
                sb.append("    - ")
                    .append(op.cat)
                    .append('/')
                    .append(op.tag.ifBlank { op.cat })
                    .append(": ")
                    .append(
                        String.format(
                            Locale.ROOT,
                            "excl=%.1fms (%.1f%%) count=%d err=%d avg=%.2fms p50=%.2fms p95=%.2fms max=%.2fms",
                            op.exclMs,
                            sharePct,
                            op.count,
                            op.errors,
                            op.avgMs,
                            op.p50Ms,
                            op.p95Ms,
                            op.maxMs,
                        ),
                    )
                if (!op.ep.isNullOrBlank()) {
                    sb.append(" ep=").append(op.ep)
                }
                sb.append('\n')
            }
        }
        if (task.slowRounds.isNotEmpty()) {
            sb.append("  slow_rounds (").append(task.slowRounds.size).append("):\n")
            for (round in task.slowRounds) {
                val topStr = round.topOps(3).joinToString(", ") { op ->
                    String.format(Locale.ROOT, "%s/%s=%.1fms(n=%d)", op.cat, op.tag.ifBlank { op.cat }, op.exclMs, op.count)
                }
                sb.append(
                    String.format(
                        Locale.ROOT,
                        "    - #%d %.1fms",
                        round.roundIndex,
                        round.roundMs,
                    ),
                )
                if (topStr.isNotEmpty()) {
                    sb.append(" top=[").append(topStr).append(']')
                }
                sb.append('\n')
            }
        }
        if (task.modelTimings.isNotEmpty()) {
            val sortedModels = task.modelTimings.sortedByDescending { it.totalMs }
            sb.append("  model_timings:\n")
            for (m in sortedModels) {
                sb.append("    - ")
                    .append(m.model.ifBlank { "unknown" })
                    .append(" [")
                    .append(m.action.ifBlank { m.task.ifBlank { "unknown" } })
                    .append("]: ")
                    .append(
                        String.format(
                            Locale.ROOT,
                            "calls=%d err=%d cold=%d total=%.1fms avg=%.2fms p50=%.2fms p95=%.2fms max=%.2fms",
                            m.calls,
                            m.errors,
                            m.coldCalls,
                            m.totalMs,
                            m.avgMs,
                            m.p50Ms,
                            m.p95Ms,
                            m.maxMs,
                        ),
                    )
                if (!m.ep.isNullOrBlank()) {
                    sb.append(" ep=").append(m.ep)
                }
                sb.append('\n')
            }
        }
        task.fishingFunnel?.let { f ->
            sb.append(
                String.format(
                    Locale.ROOT,
                    "  fishing_funnel: casts=%d catches=%d pre_bite_escape=%d hooked_lost=%d empty_casts=%d verify_rejects=%d aim_cancels=%d\n",
                    f.casts,
                    f.catches,
                    f.preBiteEscape,
                    f.hookedLost,
                    f.emptyCasts,
                    f.verifyRejects,
                    f.aimCancels,
                ),
            )
        }
    }
}
