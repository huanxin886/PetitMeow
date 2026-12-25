package com.aliothmoon.maafw.runner

import io.github.huanxin886.petitmeow.core.logging.ModelTimingSummary
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import java.util.Locale
import kotlin.math.max
import kotlin.math.min

/** Per-(task, action, model) inference latency summary emitted by native agent (`G-10`). */
data class ModelTimingEntry(
    val task: String,
    val action: String,
    val model: String,
    val calls: Long,
    val errors: Long,
    val coldCalls: Long,
    val avgMs: Double,
    val p50Ms: Double,
    val p95Ms: Double,
    val minMs: Double,
    val maxMs: Double,
    val totalMs: Double,
    val ep: String? = null,
    val fallbackReason: String? = null,
) {
    val bucketKey: String get() = "$task|$action|$model"

    fun formatCompactLine(): String {
        val base = String.format(
            Locale.US,
            "[%s/%s] %s calls=%d err=%d cold=%d avg=%.2fms p50=%.2fms p95=%.2fms max=%.2fms",
            task,
            action,
            model,
            calls,
            errors,
            coldCalls,
            avgMs,
            p50Ms,
            p95Ms,
            maxMs,
        )
        return if (!ep.isNullOrBlank()) "$base ep=$ep" else base
    }

    fun toSummary(): ModelTimingSummary = ModelTimingSummary(
        task = task,
        action = action,
        model = model,
        calls = calls,
        errors = errors,
        coldCalls = coldCalls,
        avgMs = avgMs,
        p50Ms = p50Ms,
        p95Ms = p95Ms,
        minMs = minMs,
        maxMs = maxMs,
        totalMs = totalMs,
        ep = ep,
        fallbackReason = fallbackReason,
    )
}

/** 将 `:core` 持久化模型 [ModelTimingSummary] 还原为实时指标总线使用的 [ModelTimingEntry]。 */
fun ModelTimingSummary.toModelTimingEntry(): ModelTimingEntry = ModelTimingEntry(
    task = task,
    action = action,
    model = model,
    calls = calls,
    errors = errors,
    coldCalls = coldCalls,
    avgMs = avgMs,
    p50Ms = p50Ms,
    p95Ms = p95Ms,
    minMs = minMs,
    maxMs = maxMs,
    totalMs = totalMs,
    ep = ep,
    fallbackReason = fallbackReason,
)

/** Parses a `model_inference_summary` `@@PETIT:METRIC@@` payload into [ModelTimingEntry]. */
fun ParsedMetricPayload.toModelTimingEntry(): ModelTimingEntry? {
    if (extras["event"] != MODEL_INFERENCE_SUMMARY_EVENT) return null
    val model = extras["model"]?.trim()?.takeIf(String::isNotEmpty) ?: return null
    val action = extras["action"]?.trim()?.takeIf(String::isNotEmpty) ?: "unknown"
    val taskName = task?.trim()?.takeIf(String::isNotEmpty) ?: action
    val calls = counters["calls"]?.toLong() ?: return null
    if (calls <= 0L) return null
    val errors = (counters["errors"]?.toLong() ?: 0L).coerceAtLeast(0L)
    val coldCalls = (counters["cold_calls"]?.toLong() ?: 0L).coerceAtLeast(0L)
    val totalMs = (counters["total_ms"] ?: 0.0).coerceAtLeast(0.0)
    val avgMs = (counters["avg_ms"] ?: (totalMs / calls)).coerceAtLeast(0.0)
    val p50Ms = (counters["p50_ms"] ?: avgMs).coerceAtLeast(0.0)
    val p95Ms = (counters["p95_ms"] ?: p50Ms).coerceAtLeast(0.0)
    val minMs = (counters["min_ms"] ?: avgMs).coerceAtLeast(0.0)
    val maxMs = (counters["max_ms"] ?: p95Ms).coerceAtLeast(minMs)
    val ep = sanitizeSingleLineEpField(
        extras["actual_ep"] ?: extras["active_ep"] ?: extras["activeEp"] ?: extras["ep"] ?: extras["inference_ep"],
    )
    val fallbackReason = sanitizeSingleLineEpField(
        extras["fallback_reason"] ?: extras["ep_fallback_reason"] ?: extras["reason"],
    )
    return ModelTimingEntry(
        task = taskName,
        action = action,
        model = model,
        calls = calls,
        errors = errors,
        coldCalls = coldCalls,
        avgMs = avgMs,
        p50Ms = p50Ms,
        p95Ms = p95Ms,
        minMs = minMs,
        maxMs = maxMs,
        totalMs = totalMs,
        ep = ep,
        fallbackReason = fallbackReason,
    )
}

/** Thread-safe bounded accumulator for per-model inference latency summaries within a run. */
class ModelInferenceMetricsStore(
    private val maxBuckets: Int = DEFAULT_MAX_BUCKETS,
) {
    private val lock = Any()
    private val buckets = LinkedHashMap<String, ModelTimingEntry>()

    fun record(entry: ModelTimingEntry) {
        synchronized(lock) {
            val key = entry.bucketKey
            val existing = buckets[key]
            if (existing == null) {
                if (buckets.size >= maxBuckets) {
                    val oldestKey = buckets.keys.firstOrNull()
                    if (oldestKey != null) buckets.remove(oldestKey)
                }
                buckets[key] = entry
            } else {
                val totalCalls = existing.calls + entry.calls
                val totalMs = existing.totalMs + entry.totalMs
                buckets[key] = existing.copy(
                    calls = totalCalls,
                    errors = existing.errors + entry.errors,
                    coldCalls = existing.coldCalls + entry.coldCalls,
                    avgMs = if (totalCalls > 0L) totalMs / totalCalls else 0.0,
                    p50Ms = entry.p50Ms,
                    p95Ms = max(existing.p95Ms, entry.p95Ms),
                    minMs = min(existing.minMs, entry.minMs),
                    maxMs = max(existing.maxMs, entry.maxMs),
                    totalMs = totalMs,
                    ep = entry.ep ?: existing.ep,
                    fallbackReason = entry.fallbackReason ?: existing.fallbackReason,
                )
            }
        }
    }

    fun snapshot(): List<ModelTimingEntry> = synchronized(lock) {
        buckets.values.sortedByDescending { it.totalMs }
    }

    fun formatDiagnosticLines(): List<String> = snapshot().map { it.formatCompactLine() }

    fun reset() {
        synchronized(lock) {
            buckets.clear()
        }
    }

    companion object {
        const val DEFAULT_MAX_BUCKETS = 64
    }
}

const val MODEL_INFERENCE_SUMMARY_EVENT = "model_inference_summary"
const val MODEL_EP_FALLBACK_EVENT = "model_ep_fallback"
const val MODEL_EP_CIRCUIT_OPEN_EVENT = "model_ep_circuit_open"
const val MODEL_EP_STATUS_EVENT = "model_ep_status"
const val MODEL_EP_SUMMARY_EVENT = "model_ep_summary"

private fun sanitizeSingleLineEpField(raw: String?): String? =
    raw?.replace("\r\n", " ")
        ?.replace('\r', ' ')
        ?.replace('\n', ' ')
        ?.trim()
        ?.takeIf(String::isNotEmpty)

/** 判断 `@@PETIT:METRIC@@` 载荷是否为推理后端降级/熔断或实际 EP 状态/摘要事件。 */
internal fun isModelEpMetricEvent(payload: ParsedMetricPayload): Boolean {
    val eventName = payload.extras["event"]
    if (eventName == MODEL_EP_FALLBACK_EVENT ||
        eventName == MODEL_EP_CIRCUIT_OPEN_EVENT ||
        eventName == MODEL_EP_STATUS_EVENT ||
        eventName == MODEL_EP_SUMMARY_EVENT
    ) {
        return true
    }
    return payload.errorCode == ObservabilityErrorCode.MODEL_EP_FALLBACK ||
        payload.errorCode == ObservabilityErrorCode.MODEL_EP_CIRCUIT_OPEN
}

/** 判断 EP 诊断备注是否属于高优先级降级/熔断告警（淘汰保护，避免被常规 `MODEL_EP` 覆盖挤出）。 */
internal fun isHighPriorityModelEpNote(note: String): Boolean =
    note.startsWith(ObservabilityErrorCode.MODEL_EP_FALLBACK) ||
        note.startsWith(ObservabilityErrorCode.MODEL_EP_CIRCUIT_OPEN)

/** 提取 EP 诊断备注的稳定语义键（剥离随每次冷加载波动的耗时数值字段，使同模型重载原地更新而不刷满容量）。 */
internal fun modelEpNoteIdentityKey(note: String): String {
    val stableTokens = note.trim().split(Regex("\\s+")).filterNot { token ->
        token.startsWith("load_ms=") ||
            token.startsWith("session_ms=") ||
            token.startsWith("probe_ms=") ||
            token.startsWith("probe_cache=") ||
            token.startsWith("reused=")
    }
    return stableTokens.joinToString(" ").ifEmpty { note.trim() }
}

/** 按稳定语义键合并多来源 EP 备注，后到者覆盖更新最新耗时，不产生重复行。 */
internal fun mergeModelEpNotes(primary: List<String>, secondary: List<String>): List<String> {
    if (primary.isEmpty() && secondary.isEmpty()) return emptyList()
    val merged = LinkedHashMap<String, String>()
    primary.forEach { note ->
        val clean = note.trim()
        if (clean.isNotEmpty()) merged[modelEpNoteIdentityKey(clean)] = clean
    }
    secondary.forEach { note ->
        val clean = note.trim()
        if (clean.isNotEmpty()) merged[modelEpNoteIdentityKey(clean)] = clean
    }
    return merged.values.toList()
}

/** 将 EP 降级/熔断/实际后端指标格式化为单行可读诊断摘要，供报告与导出直接展示。 */
internal fun formatModelEpMetricNote(payload: ParsedMetricPayload): String? {
    val eventName = payload.extras["event"]
    val epCode = when {
        payload.errorCode == ObservabilityErrorCode.MODEL_EP_FALLBACK ||
            payload.errorCode == ObservabilityErrorCode.MODEL_EP_CIRCUIT_OPEN -> payload.errorCode
        eventName == MODEL_EP_FALLBACK_EVENT -> ObservabilityErrorCode.MODEL_EP_FALLBACK
        eventName == MODEL_EP_CIRCUIT_OPEN_EVENT -> ObservabilityErrorCode.MODEL_EP_CIRCUIT_OPEN
        else -> null
    }
    val model = sanitizeSingleLineEpField(payload.extras["model"])
    val requestedEp = sanitizeSingleLineEpField(payload.extras["requested_ep"] ?: payload.extras["requestedEp"])
    val actualEp = sanitizeSingleLineEpField(
        payload.extras["actual_ep"]
            ?: payload.extras["active_ep"]
            ?: payload.extras["activeEp"]
            ?: payload.extras["ep"]
            ?: payload.extras["inference_ep"],
    )
    val reason = sanitizeSingleLineEpField(
        payload.extras["fallback_reason"] ?: payload.extras["reason"] ?: payload.extras["detail"],
    )
    val loadMs = payload.counters["load_ms"]?.takeIf { it.isFinite() && it > 0.0 }
    val sessionMs = payload.counters["session_ms"]?.takeIf { it.isFinite() && it > 0.0 }
    val probeMs = payload.counters["probe_ms"]?.takeIf { it.isFinite() && it > 0.0 }
    val probeCacheHit = payload.extras["nnapi_probe_hit_cache"]?.trim()?.equals("true", ignoreCase = true) == true
    val reused = payload.extras["reused"]?.trim()?.equals("true", ignoreCase = true) == true
    if (epCode == null && actualEp == null) return null
    return buildString {
        if (epCode != null) append(epCode) else append("MODEL_EP")
        if (model != null) append(" model=").append(model)
        if (requestedEp != null) append(" requested_ep=").append(requestedEp)
        if (actualEp != null) append(" actual_ep=").append(actualEp)
        if (loadMs != null) append(" load_ms=").append(String.format(Locale.US, "%.1f", loadMs))
        if (sessionMs != null) append(" session_ms=").append(String.format(Locale.US, "%.1f", sessionMs))
        if (probeMs != null) append(" probe_ms=").append(String.format(Locale.US, "%.1f", probeMs))
        if (probeCacheHit) append(" probe_cache=true")
        if (reused) append(" reused=true")
        if (reason != null) append(" detail=").append(reason)
    }
}

/** 从带 EP 字段的 [ModelTimingEntry] 提炼精简后端摘要。 */
internal fun ModelTimingEntry.toModelEpNoteOrNull(): String? {
    val cleanModel = sanitizeSingleLineEpField(model) ?: return null
    val actualEp = sanitizeSingleLineEpField(ep)
    val reason = sanitizeSingleLineEpField(fallbackReason)
    if (actualEp == null && reason == null) return null
    return buildString {
        append("MODEL_EP model=").append(cleanModel)
        if (actualEp != null) append(" actual_ep=").append(actualEp)
        if (reason != null) append(" detail=").append(reason)
    }
}
