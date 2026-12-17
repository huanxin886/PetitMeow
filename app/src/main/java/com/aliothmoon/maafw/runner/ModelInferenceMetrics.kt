package com.aliothmoon.maafw.runner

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
) {
    val bucketKey: String get() = "$task|$action|$model"

    fun formatCompactLine(): String = String.format(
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
}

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
