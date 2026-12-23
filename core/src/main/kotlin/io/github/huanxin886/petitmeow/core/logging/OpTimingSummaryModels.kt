package io.github.huanxin886.petitmeow.core.logging

import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import java.util.Locale
import kotlin.math.max

/** 结构化钓鱼漏斗汇总（对应 `event == "fishing_funnel_summary"`）。 */
@Serializable
data class FishingFunnelSummary(
    @SerialName("schema_version") val schemaVersion: Int = OP_TIMING_SCHEMA_VERSION,
    val task: String = "",
    val casts: Int = 0,
    val catches: Int = 0,
    @SerialName("pre_bite_escape") val preBiteEscape: Int = 0,
    @SerialName("hooked_lost") val hookedLost: Int = 0,
    @SerialName("empty_casts") val emptyCasts: Int = 0,
    @SerialName("verify_rejects") val verifyRejects: Int = 0,
    @SerialName("aim_cancels") val aimCancels: Int = 0,
) {
    fun sanitized(): FishingFunnelSummary = copy(
        schemaVersion = schemaVersion.coerceAtLeast(1),
        task = sanitizeSingleLine(task, MAX_LOCAL_TEXT_LEN),
        casts = casts.coerceAtLeast(0),
        catches = catches.coerceAtLeast(0),
        preBiteEscape = preBiteEscape.coerceAtLeast(0),
        hookedLost = hookedLost.coerceAtLeast(0),
        emptyCasts = emptyCasts.coerceAtLeast(0),
        verifyRejects = verifyRejects.coerceAtLeast(0),
        aimCancels = aimCancels.coerceAtLeast(0),
    )

    val hasAnyEvent: Boolean
        get() = casts > 0 || catches > 0 || preBiteEscape > 0 || hookedLost > 0 ||
            emptyCasts > 0 || verifyRejects > 0 || aimCancels > 0
}

/** 可持久化的模型推理分桶耗时汇总（融合 `model_inference_summary` 与 `task_timing` 推理项）。 */
@Serializable
data class ModelTimingSummary(
    val task: String = "",
    val action: String = "",
    val model: String = "",
    val calls: Long = 0L,
    val errors: Long = 0L,
    @SerialName("cold_calls") val coldCalls: Long = 0L,
    @SerialName("avg_ms") val avgMs: Double = 0.0,
    @SerialName("p50_ms") val p50Ms: Double = 0.0,
    @SerialName("p95_ms") val p95Ms: Double = 0.0,
    @SerialName("min_ms") val minMs: Double = 0.0,
    @SerialName("max_ms") val maxMs: Double = 0.0,
    @SerialName("total_ms") val totalMs: Double = 0.0,
    val ep: String? = null,
    @SerialName("fallback_reason") val fallbackReason: String? = null,
) {
    val bucketKey: String get() = "$task|$action|$model"

    fun sanitized(): ModelTimingSummary {
        val safeCalls = calls.coerceAtLeast(0L)
        val safeTotal = sanitizeNonNegDouble(totalMs)
        val rawAvg = sanitizeNonNegDouble(avgMs)
        val effAvg = if (rawAvg > 0.0) rawAvg else if (safeCalls > 0L) safeTotal / safeCalls else 0.0
        val safeP50 = sanitizeNonNegDouble(p50Ms).let { if (it > 0.0) it else effAvg }
        val safeP95 = sanitizeNonNegDouble(p95Ms).let { if (it > 0.0) it else safeP50 }
        val safeMin = sanitizeNonNegDouble(minMs)
        val safeMax = max(sanitizeNonNegDouble(maxMs), safeP95)
        return copy(
            task = sanitizeSingleLine(task, MAX_LOCAL_TEXT_LEN),
            action = sanitizeSingleLine(action, MAX_LOCAL_TEXT_LEN),
            model = sanitizeSingleLine(model, MAX_LOCAL_TEXT_LEN),
            calls = safeCalls,
            errors = errors.coerceAtLeast(0L),
            coldCalls = coldCalls.coerceAtLeast(0L),
            avgMs = effAvg,
            p50Ms = safeP50,
            p95Ms = safeP95,
            minMs = safeMin,
            maxMs = safeMax,
            totalMs = safeTotal,
            ep = ep?.let { sanitizeSingleLine(it, 32).ifEmpty { null } },
            fallbackReason = fallbackReason?.let { sanitizeSingleLine(it, 128).ifEmpty { null } },
        )
    }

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
}

/** Opt-in 远端遥测外发用白名单单项操作指标（仅枚举 `cat` + 安全 `tag` + 纯数值，零 PII）。 */
@Serializable
data class SafeOpTimingMetric(
    val cat: String = "other",
    val tag: String = "other",
    @SerialName("n") val count: Long = 0L,
    @SerialName("err") val errors: Long = 0L,
    @SerialName("excl_ms") val exclMs: Double = 0.0,
    @SerialName("avg_ms") val avgMs: Double = 0.0,
    @SerialName("p95_ms") val p95Ms: Double = 0.0,
    @SerialName("max_ms") val maxMs: Double = 0.0,
)

/** Opt-in 远端遥测外发用纯数值钓鱼漏斗投影（剥离任务名等一切自由文本）。 */
@Serializable
data class SafeFishingFunnelMetric(
    val casts: Int = 0,
    val catches: Int = 0,
    @SerialName("pre_bite_escape") val preBiteEscape: Int = 0,
    @SerialName("hooked_lost") val hookedLost: Int = 0,
    @SerialName("empty_casts") val emptyCasts: Int = 0,
    @SerialName("verify_rejects") val verifyRejects: Int = 0,
    @SerialName("aim_cancels") val aimCancels: Int = 0,
)

/**
 * 远端遥测外发用耗时摘要（随 `POST /ingest/v1/runs` 匿名汇总一并附带）。
 * 受主遥测开关门控（默认关闭零外发），无独立第三开关。
 */
@Serializable
data class SafeTelemetryTimingSummary(
    @SerialName("schema_version") val schemaVersion: Int = OP_TIMING_SCHEMA_VERSION,
    val rounds: Int = 0,
    @SerialName("slow_rounds") val slowRounds: Int = 0,
    @SerialName("elapsed_ms") val elapsedMs: Double = 0.0,
    @SerialName("top_ops") val topOps: List<SafeOpTimingMetric> = emptyList(),
    @SerialName("fishing_funnel") val fishingFunnel: SafeFishingFunnelMetric? = null,
)

/** [OpTimingAggregator] 对外发布的不可变聚合快照。 */
data class OpTimingSnapshot(
    val lastRound: RoundTimingSnapshot? = null,
    val slowRounds: List<RoundTimingSnapshot> = emptyList(),
    val opTimings: List<OpTimingEntry> = emptyList(),
    val modelTimings: List<ModelTimingSummary> = emptyList(),
    val fishingFunnel: FishingFunnelSummary? = null,
    val totalRounds: Int = 0,
    val elapsedMs: Double = 0.0,
) {
    val hasAnyTiming: Boolean
        get() = lastRound != null ||
            slowRounds.isNotEmpty() ||
            opTimings.isNotEmpty() ||
            modelTimings.isNotEmpty() ||
            fishingFunnel != null ||
            totalRounds > 0 ||
            elapsedMs > 0.0
}
