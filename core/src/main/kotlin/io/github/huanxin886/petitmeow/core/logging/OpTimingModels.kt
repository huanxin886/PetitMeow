package io.github.huanxin886.petitmeow.core.logging

import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import java.util.Locale
import kotlin.math.max
import kotlin.math.min
import kotlin.math.round

/** 跨端操作耗时协议版本号（与 C++ `OperationTracer` / `FishingFunnel` 1:1 对齐）。 */
const val OP_TIMING_SCHEMA_VERSION = 2

const val OP_TIMING_EVENT_ROUND_METRICS = "round_metrics"
const val OP_TIMING_EVENT_TASK_TIMING = "task_timing"
const val OP_TIMING_EVENT_FISHING_FUNNEL = "fishing_funnel_summary"

/** 需要被 LiveRunMetrics 与 TelemetryController 早拦截的操作耗时与漏斗事件集合。 */
val OP_TIMING_EVENT_NAMES: Set<String> = setOf(
    OP_TIMING_EVENT_ROUND_METRICS,
    OP_TIMING_EVENT_TASK_TIMING,
    OP_TIMING_EVENT_FISHING_FUNNEL,
)

/** 与 C++ `OpCategory` 17 个固定小写枚举严格对齐的白名单集合。 */
val OP_TIMING_ALLOWED_CATEGORIES: Set<String> = setOf(
    "round", "capture", "inference", "ocr", "navigation",
    "camera_turn", "joystick_move", "touch", "guard_overlay", "guard_network",
    "dialogue", "auto_eat", "tool_switch", "phone_menu", "sleep_wait",
    "action", "other",
)

private val SAFE_TELEMETRY_TAG_RE = Regex("^[A-Za-z0-9_]{1,48}$")
private val LONG_DIGIT_RUN_RE = Regex("\\d{6,}")
private const val OP_TRACER_MAX_TAG_LEN = 47
private const val MAX_LOCAL_TEXT_LEN = 96
private const val MAX_OPS_PER_SNAPSHOT = 64

private val OP_TIMING_JSON = Json {
    ignoreUnknownKeys = true
    isLenient = true
    coerceInputValues = true
}

/** 单项操作耗时统计（兼容 `round_metrics.ops[]` 与 `task_timing.ops[]`）。 */
@Serializable
data class OpTimingEntry(
    val cat: String = "other",
    val tag: String = "",
    @SerialName("n") val count: Long = 0L,
    @SerialName("err") val errors: Long = 0L,
    @SerialName("cold") val coldCalls: Long = 0L,
    val ep: String? = null,
    @SerialName("total_ms") val totalMs: Double = 0.0,
    @SerialName("excl_ms") val exclMs: Double = 0.0,
    @SerialName("avg_ms") val avgMs: Double = 0.0,
    @SerialName("p50_ms") val p50Ms: Double = 0.0,
    @SerialName("p95_ms") val p95Ms: Double = 0.0,
    @SerialName("max_ms") val maxMs: Double = 0.0,
) {
    /** 归一化非法数值与空白字段；若 `round_metrics` 省略 `avg_ms`，自动按 `total_ms / count` 推算。 */
    fun sanitized(): OpTimingEntry {
        val safeCat = sanitizeOpCategory(cat)
        val safeTag = sanitizeSingleLine(tag, MAX_LOCAL_TEXT_LEN).ifEmpty { safeCat }
        val safeCount = count.coerceAtLeast(0L)
        val safeErrors = errors.coerceAtLeast(0L)
        val safeCold = coldCalls.coerceAtLeast(0L)
        val safeTotal = sanitizeNonNegDouble(totalMs)
        val safeExcl = sanitizeNonNegDouble(exclMs)
        val rawAvg = sanitizeNonNegDouble(avgMs)
        val effAvg = if (rawAvg > 0.0) {
            rawAvg
        } else if (safeCount > 0L && safeTotal > 0.0) {
            safeTotal / safeCount
        } else {
            0.0
        }
        val safeMax = sanitizeNonNegDouble(maxMs)
        val safeP50 = sanitizeNonNegDouble(p50Ms)
        val safeP95 = sanitizeNonNegDouble(p95Ms)
        return copy(
            cat = safeCat,
            tag = safeTag,
            count = safeCount,
            errors = safeErrors,
            coldCalls = safeCold,
            ep = ep?.let { sanitizeSingleLine(it, 32).ifEmpty { null } },
            totalMs = safeTotal,
            exclMs = safeExcl,
            avgMs = effAvg,
            p50Ms = safeP50,
            p95Ms = safeP95,
            maxMs = safeMax,
        )
    }
}

/** 单轮耗时快照（对应 `event == "round_metrics"`）。 */
@Serializable
data class RoundTimingSnapshot(
    @SerialName("schema_version") val schemaVersion: Int = OP_TIMING_SCHEMA_VERSION,
    val task: String = "",
    val domain: String = "",
    @SerialName("round_index") val roundIndex: Int = 0,
    @SerialName("round_ms") val roundMs: Double = 0.0,
    @SerialName("slow_round") val slowRound: Boolean = false,
    val ops: List<OpTimingEntry> = emptyList(),
) {
    fun sanitized(): RoundTimingSnapshot = copy(
        schemaVersion = schemaVersion.coerceAtLeast(1),
        task = sanitizeSingleLine(task, MAX_LOCAL_TEXT_LEN),
        domain = sanitizeSingleLine(domain, 48),
        roundIndex = roundIndex.coerceAtLeast(0),
        roundMs = sanitizeNonNegDouble(roundMs),
        ops = ops
            .asSequence()
            .map { it.sanitized() }
            .filter { it.count > 0L || it.totalMs > 0.0 || it.exclMs > 0.0 }
            .sortedWith(OP_TIMING_ORDER)
            .take(MAX_OPS_PER_SNAPSHOT)
            .toList(),
    )

    /** 返回本轮按 `excl_ms` 降序排列的 Top-N 慢操作。 */
    fun topOps(limit: Int = 3): List<OpTimingEntry> =
        ops.sortedWith(OP_TIMING_ORDER).take(limit.coerceAtLeast(0))
}

/** 整任务/动作聚合耗时汇总（对应 `event == "task_timing"`）。 */
@Serializable
data class TaskTimingSummary(
    @SerialName("schema_version") val schemaVersion: Int = OP_TIMING_SCHEMA_VERSION,
    val task: String = "",
    val action: String = "",
    val domain: String = "",
    val rounds: Int = 0,
    @SerialName("elapsed_ms") val elapsedMs: Double = 0.0,
    val ops: List<OpTimingEntry> = emptyList(),
) {
    fun sanitized(): TaskTimingSummary = copy(
        schemaVersion = schemaVersion.coerceAtLeast(1),
        task = sanitizeSingleLine(task, MAX_LOCAL_TEXT_LEN),
        action = sanitizeSingleLine(action, MAX_LOCAL_TEXT_LEN),
        domain = sanitizeSingleLine(domain, 48),
        rounds = rounds.coerceAtLeast(0),
        elapsedMs = sanitizeNonNegDouble(elapsedMs),
        ops = ops
            .asSequence()
            .map { it.sanitized() }
            .filter { it.count > 0L || it.totalMs > 0.0 || it.exclMs > 0.0 }
            .sortedWith(OP_TIMING_ORDER)
            .take(MAX_OPS_PER_SNAPSHOT)
            .toList(),
    )
}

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

/** Opt-in 远端遥测外发用耗时摘要（随 `POST /ingest/v1/runs` 可选附加，默认关闭零外发）。 */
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
            totalRounds > 0
}

/**
 * 纯 JVM 线程安全操作耗时与模型推理聚合器：
 * - 消费 `round_metrics` 更新 [lastRound] 并维护有界慢轮环（默认上限 10）；
 * - 消费 `task_timing` 合并生成按 `excl_ms` 降序排列的 `opTimings`，并自动提取 `cat == "inference"`
 *   补充/融合进 `modelTimings`（与 `model_inference_summary` 同键去重不双计）；
 * - 消费 `fishing_funnel_summary` 保存结构化钓鱼漏斗；
 * - 提供 [topBottlenecks] 与严格白名单外发投影 [toSafeTelemetrySummary]。
 */
class OpTimingAggregator(
    private val maxSlowRounds: Int = DEFAULT_MAX_SLOW_ROUNDS,
    private val maxModelBuckets: Int = DEFAULT_MAX_MODEL_BUCKETS,
) {
    private val lock = Any()
    private val safeSlowLimit = maxSlowRounds.coerceAtLeast(1)
    private val safeModelLimit = maxModelBuckets.coerceAtLeast(1)

    private var lastRound: RoundTimingSnapshot? = null
    private val slowRoundsRing = ArrayDeque<RoundTimingSnapshot>(safeSlowLimit)
    private val mergedOpBuckets = LinkedHashMap<Pair<String, String>, OpTimingEntry>()
    private val summaryModelBuckets = LinkedHashMap<String, ModelTimingSummary>()
    private val tracerInferenceBuckets = LinkedHashMap<String, ModelTimingSummary>()
    private var fishingFunnel: FishingFunnelSummary? = null
    private var totalRounds: Int = 0
    private var taskElapsedMs: Double = 0.0
    private var observedRoundCount: Int = 0

    fun recordRound(snapshot: RoundTimingSnapshot) {
        val clean = snapshot.sanitized()
        synchronized(lock) {
            lastRound = clean
            observedRoundCount++
            totalRounds = maxOf(totalRounds, clean.roundIndex, observedRoundCount)
            if (clean.slowRound) {
                if (slowRoundsRing.size >= safeSlowLimit) {
                    slowRoundsRing.removeFirst()
                }
                slowRoundsRing.addLast(clean)
            }
        }
    }

    fun recordTaskTiming(summary: TaskTimingSummary) {
        val clean = summary.sanitized()
        synchronized(lock) {
            totalRounds = maxOf(totalRounds, clean.rounds)
            taskElapsedMs += clean.elapsedMs
            val fallbackTask = clean.task.ifEmpty { clean.action.ifEmpty { "unknown" } }
            val fallbackAction = clean.action.ifEmpty { fallbackTask }
            for (op in clean.ops) {
                mergeOpEntryLocked(op)
                if (op.cat == "inference" && op.count > 0L) {
                    val modelEntry = ModelTimingSummary(
                        task = fallbackTask,
                        action = fallbackAction,
                        model = op.tag.ifEmpty { "inference" },
                        calls = op.count,
                        errors = op.errors,
                        coldCalls = op.coldCalls,
                        avgMs = op.avgMs,
                        p50Ms = op.p50Ms,
                        p95Ms = op.p95Ms,
                        minMs = 0.0,
                        maxMs = op.maxMs,
                        totalMs = op.totalMs,
                        ep = op.ep,
                    ).sanitized()
                    accumulateModelBucketLocked(tracerInferenceBuckets, modelEntry)
                }
            }
        }
    }

    fun recordModelInferenceSummary(summary: ModelTimingSummary) {
        val clean = summary.sanitized()
        if (clean.calls <= 0L || clean.model.isEmpty()) return
        synchronized(lock) {
            accumulateModelBucketLocked(summaryModelBuckets, clean)
        }
    }

    fun recordFishingFunnel(summary: FishingFunnelSummary) {
        val clean = summary.sanitized()
        synchronized(lock) {
            fishingFunnel = clean
        }
    }

    /** 按事件名直接解析 JSON 并合入聚合器；无法识别或畸形 JSON 返回 false。 */
    fun consumeEventJson(eventName: String, rawJson: String): Boolean = when (eventName) {
        OP_TIMING_EVENT_ROUND_METRICS -> {
            val parsed = parseRoundMetrics(rawJson) ?: return false
            recordRound(parsed)
            true
        }
        OP_TIMING_EVENT_TASK_TIMING -> {
            val parsed = parseTaskTiming(rawJson) ?: return false
            recordTaskTiming(parsed)
            true
        }
        OP_TIMING_EVENT_FISHING_FUNNEL -> {
            val parsed = parseFishingFunnel(rawJson) ?: return false
            recordFishingFunnel(parsed)
            true
        }
        else -> false
    }

    /** 返回按 `excl_ms` 降序排列的 Top-N 瓶颈操作；尚未收到 `task_timing` 时回退到最近一轮 `ops`。 */
    fun topBottlenecks(limit: Int = 3): List<OpTimingEntry> {
        val safeLimit = limit.coerceAtLeast(0)
        if (safeLimit == 0) return emptyList()
        return synchronized(lock) {
            val source = if (mergedOpBuckets.isNotEmpty()) {
                mergedOpBuckets.values.sortedWith(OP_TIMING_ORDER)
            } else {
                lastRound?.ops.orEmpty().sortedWith(OP_TIMING_ORDER)
            }
            source.take(safeLimit)
        }
    }

    /**
     * 构造严格白名单的 Opt-in 远端遥测耗时投影：
     * - `cat` 必须属于 17 类固定枚举（越界回退 `"other"`）；
     * - `tag` 必须满足 `^[A-Za-z0-9_]{1,48}$` 且通过 [UnifiedRedactor] 外发脱敏守卫，否则降级 `"other"`；
     * - 零自由文本、零路径、零 OCR、零 UID；无耗时数据时返回 `null`。
     */
    fun toSafeTelemetrySummary(
        maxOps: Int = DEFAULT_SAFE_MAX_OPS,
        dynamicSecrets: Collection<String> = emptyList(),
    ): SafeTelemetryTimingSummary? = synchronized(lock) {
        val sourceOps = if (mergedOpBuckets.isNotEmpty()) {
            mergedOpBuckets.values.sortedWith(OP_TIMING_ORDER)
        } else {
            lastRound?.ops.orEmpty().sortedWith(OP_TIMING_ORDER)
        }
        val funnel = fishingFunnel
        if (sourceOps.isEmpty() && totalRounds == 0 && slowRoundsRing.isEmpty() && funnel == null) {
            return@synchronized null
        }
        val safeOps = sourceOps
            .take(maxOps.coerceAtLeast(1))
            .map { op ->
                SafeOpTimingMetric(
                    cat = op.cat,
                    tag = op.tag,
                    count = op.count,
                    errors = op.errors,
                    exclMs = op.exclMs,
                    avgMs = op.avgMs,
                    p95Ms = op.p95Ms,
                    maxMs = op.maxMs,
                )
            }
        val safeFunnel = funnel?.let { f ->
            SafeFishingFunnelMetric(
                casts = f.casts,
                catches = f.catches,
                preBiteEscape = f.preBiteEscape,
                hookedLost = f.hookedLost,
                emptyCasts = f.emptyCasts,
                verifyRejects = f.verifyRejects,
                aimCancels = f.aimCancels,
            )
        }
        val elapsed = if (taskElapsedMs > 0.0) taskElapsedMs else (lastRound?.roundMs ?: 0.0)
        sanitizeSafeTelemetrySummary(
            raw = SafeTelemetryTimingSummary(
                schemaVersion = OP_TIMING_SCHEMA_VERSION,
                rounds = totalRounds,
                slowRounds = slowRoundsRing.size,
                elapsedMs = elapsed,
                topOps = safeOps,
                fishingFunnel = safeFunnel,
            ),
            dynamicSecrets = dynamicSecrets,
            maxOps = maxOps,
        )
    }

    fun snapshot(): OpTimingSnapshot = synchronized(lock) {
        OpTimingSnapshot(
            lastRound = lastRound,
            slowRounds = slowRoundsRing.toList(),
            opTimings = mergedOpBuckets.values.sortedWith(OP_TIMING_ORDER),
            modelTimings = fuseModelTimingsLocked(),
            fishingFunnel = fishingFunnel,
            totalRounds = totalRounds,
            elapsedMs = taskElapsedMs,
        )
    }

    fun reset() {
        synchronized(lock) {
            lastRound = null
            slowRoundsRing.clear()
            mergedOpBuckets.clear()
            summaryModelBuckets.clear()
            tracerInferenceBuckets.clear()
            fishingFunnel = null
            totalRounds = 0
            taskElapsedMs = 0.0
            observedRoundCount = 0
        }
    }

    /** 切换任务实例时清空任务级聚合状态，防止前序任务残留串入新任务。 */
    fun resetForTask() = reset()

    private fun mergeOpEntryLocked(incoming: OpTimingEntry) {
        val key = incoming.cat to incoming.tag
        val existing = mergedOpBuckets[key]
        if (existing == null) {
            if (mergedOpBuckets.size >= MAX_OPS_PER_SNAPSHOT) return
            mergedOpBuckets[key] = incoming
            return
        }
        val totalCalls = existing.count + incoming.count
        val totalMs = existing.totalMs + incoming.totalMs
        val exclMs = existing.exclMs + incoming.exclMs
        mergedOpBuckets[key] = existing.copy(
            count = totalCalls,
            errors = existing.errors + incoming.errors,
            coldCalls = existing.coldCalls + incoming.coldCalls,
            ep = incoming.ep ?: existing.ep,
            totalMs = totalMs,
            exclMs = exclMs,
            avgMs = if (totalCalls > 0L) totalMs / totalCalls else 0.0,
            p50Ms = weightedMergeP50(existing.p50Ms, existing.count, incoming.p50Ms, incoming.count),
            p95Ms = max(existing.p95Ms, incoming.p95Ms),
            maxMs = max(existing.maxMs, incoming.maxMs),
        )
    }

    private fun accumulateModelBucketLocked(
        target: LinkedHashMap<String, ModelTimingSummary>,
        incoming: ModelTimingSummary,
    ) {
        val key = incoming.bucketKey
        val existing = target[key]
        if (existing == null) {
            if (target.size >= safeModelLimit) {
                target.keys.firstOrNull()?.let(target::remove)
            }
            target[key] = incoming
            return
        }
        val totalCalls = existing.calls + incoming.calls
        val totalMs = existing.totalMs + incoming.totalMs
        val mergedMin = mergePositiveMin(existing.minMs, incoming.minMs)
        target[key] = existing.copy(
            calls = totalCalls,
            errors = existing.errors + incoming.errors,
            coldCalls = existing.coldCalls + incoming.coldCalls,
            avgMs = if (totalCalls > 0L) totalMs / totalCalls else 0.0,
            p50Ms = weightedMergeP50(existing.p50Ms, existing.calls, incoming.p50Ms, incoming.calls),
            p95Ms = max(existing.p95Ms, incoming.p95Ms),
            minMs = mergedMin,
            maxMs = max(existing.maxMs, incoming.maxMs),
            totalMs = totalMs,
            ep = incoming.ep ?: existing.ep,
            fallbackReason = incoming.fallbackReason ?: existing.fallbackReason,
        )
    }

    /**
     * 融合 `model_inference_summary` 与 `task_timing`（`cat == "inference"`）：
     * - 仅单侧存在时直接透出；
     * - 同 `(task, action, model)` 优先精确匹配，再按与 C++ `normalize_op_tag` 1:1 对齐的归一化模型键匹配
     *   （如 `fishing/fish_det` 与 `fishing_fish_det`），融合时保留可读路径名并补齐 `ep`/`coldCalls`/`minMs`，杜绝双计。
     */
    private fun fuseModelTimingsLocked(): List<ModelTimingSummary> {
        val remainingTracers = LinkedHashMap<String, ModelTimingSummary>(tracerInferenceBuckets)
        val remainingByNorm = LinkedHashMap<String, MutableList<String>>(tracerInferenceBuckets.size)
        for ((exactKey, entry) in tracerInferenceBuckets) {
            val normKey = normalizedModelBucketKey(entry)
            remainingByNorm.getOrPut(normKey) { ArrayList(1) }.add(exactKey)
        }
        fun consumeTracer(summary: ModelTimingSummary): ModelTimingSummary? {
            remainingTracers.remove(summary.bucketKey)?.let { matched ->
                remainingByNorm[normalizedModelBucketKey(matched)]?.remove(summary.bucketKey)
                return matched
            }
            val normKey = normalizedModelBucketKey(summary)
            val candidates = remainingByNorm[normKey] ?: return null
            while (candidates.isNotEmpty()) {
                val candidateKey = candidates.removeAt(0)
                val matched = remainingTracers.remove(candidateKey)
                if (matched != null) return matched
            }
            return null
        }

        val fused = ArrayList<ModelTimingSummary>(summaryModelBuckets.size + tracerInferenceBuckets.size)
        for ((_, summary) in summaryModelBuckets) {
            val tracer = consumeTracer(summary)
            fused += if (tracer == null) {
                summary
            } else {
                val primary = if (summary.calls >= tracer.calls) summary else tracer
                val secondary = if (primary === summary) tracer else summary
                primary.copy(
                    model = summary.model.ifBlank { primary.model },
                    coldCalls = max(primary.coldCalls, secondary.coldCalls),
                    ep = primary.ep ?: secondary.ep,
                    fallbackReason = primary.fallbackReason ?: secondary.fallbackReason,
                    minMs = mergePositiveMin(primary.minMs, secondary.minMs),
                )
            }
        }
        for ((_, unmatchedTracer) in remainingTracers) {
            fused += unmatchedTracer
        }
        return fused.sortedWith(
            compareByDescending<ModelTimingSummary> { it.totalMs }
                .thenByDescending { it.calls }
                .thenBy { it.model },
        )
    }

    companion object {
        const val DEFAULT_MAX_SLOW_ROUNDS = 10
        const val DEFAULT_MAX_MODEL_BUCKETS = 64
        const val DEFAULT_SAFE_MAX_OPS = 12

        fun parseRoundMetrics(rawJson: String): RoundTimingSnapshot? =
            runCatching { OP_TIMING_JSON.decodeFromString<RoundTimingSnapshot>(rawJson).sanitized() }.getOrNull()

        fun parseTaskTiming(rawJson: String): TaskTimingSummary? =
            runCatching { OP_TIMING_JSON.decodeFromString<TaskTimingSummary>(rawJson).sanitized() }.getOrNull()

        fun parseFishingFunnel(rawJson: String): FishingFunnelSummary? =
            runCatching { OP_TIMING_JSON.decodeFromString<FishingFunnelSummary>(rawJson).sanitized() }.getOrNull()

        /** 对已构造的外发摘要执行二次白名单 + [UnifiedRedactor] 脱敏守卫，确保任何入口都无法绕过 PII 红线。 */
        fun sanitizeSafeTelemetrySummary(
            raw: SafeTelemetryTimingSummary,
            dynamicSecrets: Collection<String> = emptyList(),
            maxOps: Int = DEFAULT_SAFE_MAX_OPS,
        ): SafeTelemetryTimingSummary = SafeTelemetryTimingSummary(
            schemaVersion = raw.schemaVersion.coerceAtLeast(1),
            rounds = raw.rounds.coerceAtLeast(0),
            slowRounds = raw.slowRounds.coerceAtLeast(0),
            elapsedMs = round2(sanitizeNonNegDouble(raw.elapsedMs)),
            topOps = raw.topOps.take(maxOps.coerceAtLeast(1)).map { op ->
                SafeOpTimingMetric(
                    cat = sanitizeOpCategory(op.cat),
                    tag = sanitizeSafeTelemetryTag(op.tag, dynamicSecrets),
                    count = op.count.coerceAtLeast(0L),
                    errors = op.errors.coerceAtLeast(0L),
                    exclMs = round2(sanitizeNonNegDouble(op.exclMs)),
                    avgMs = round2(sanitizeNonNegDouble(op.avgMs)),
                    p95Ms = round2(sanitizeNonNegDouble(op.p95Ms)),
                    maxMs = round2(sanitizeNonNegDouble(op.maxMs)),
                )
            },
            fishingFunnel = raw.fishingFunnel?.let { f ->
                SafeFishingFunnelMetric(
                    casts = f.casts.coerceAtLeast(0),
                    catches = f.catches.coerceAtLeast(0),
                    preBiteEscape = f.preBiteEscape.coerceAtLeast(0),
                    hookedLost = f.hookedLost.coerceAtLeast(0),
                    emptyCasts = f.emptyCasts.coerceAtLeast(0),
                    verifyRejects = f.verifyRejects.coerceAtLeast(0),
                    aimCancels = f.aimCancels.coerceAtLeast(0),
                )
            },
        )
    }
}

val OP_TIMING_ORDER: Comparator<OpTimingEntry> =
    compareByDescending<OpTimingEntry> { it.exclMs }
        .thenByDescending { it.totalMs }
        .thenBy { it.cat }
        .thenBy { it.tag }

/** 将 `cat` 归一化为 17 类固定白名单枚举，未知值一律归并至 `"other"`。 */
fun sanitizeOpCategory(raw: String): String {
    val norm = raw.trim().lowercase(Locale.ROOT)
    return if (norm in OP_TIMING_ALLOWED_CATEGORIES) norm else "other"
}

/**
 * 校验并净化外发 `tag`：仅放行严格匹配 `^[A-Za-z0-9_]{1,48}$`、非敏感语义键且经 [UnifiedRedactor] 无改写的标识符，
 * 任何路径、OCR 文本、UID、邮箱或兑换码一律降级为 `"other"`。
 */
fun sanitizeSafeTelemetryTag(raw: String, dynamicSecrets: Collection<String> = emptyList()): String {
    val trimmed = raw.trim()
    if (!SAFE_TELEMETRY_TAG_RE.matches(trimmed)) return "other"
    if (trimmed.all(Char::isDigit) || LONG_DIGIT_RUN_RE.containsMatchIn(trimmed)) return "other"
    if (UnifiedRedactor.isSensitiveKey(trimmed, profile = RedactionProfile.EXTERNAL_TELEMETRY)) return "other"
    val redacted = UnifiedRedactor.redactText(
        input = trimmed,
        profile = RedactionProfile.EXTERNAL_TELEMETRY,
        dynamicSecrets = dynamicSecrets,
    )
    if (redacted != trimmed) return "other"
    return trimmed
}

private fun sanitizeNonNegDouble(value: Double): Double =
    if (value.isFinite() && value >= 0.0) value else 0.0

private fun round2(value: Double): Double = round(value * 100.0) / 100.0

/**
 * 与 C++ `petit::common::normalize_op_tag` 1:1 对齐的模型名归一化：
 * 将 `'/'`/`'\\'`/`'-'`/`'.'`/`'_'` 折叠为单 `'_'`，去首尾 `'_'`，截断至 47 字符；
 * 用于融合 `model_inference_summary`（如 `fishing/fish_det`）与 `task_timing`（`fishing_fish_det`）。
 */
fun normalizeOpTracerModelTag(raw: String): String {
    val sb = StringBuilder(min(raw.length, OP_TRACER_MAX_TAG_LEN))
    var digitRun = 0
    var prevUnderscore = true
    for (ch in raw.trim()) {
        val isSep = ch == '/' || ch == '\\' || ch == '-' || ch == '.' || ch == '_'
        if (isSep) {
            digitRun = 0
            if (!prevUnderscore && sb.length < OP_TRACER_MAX_TAG_LEN) {
                sb.append('_')
                prevUnderscore = true
            }
            continue
        }
        val isDigit = ch in '0'..'9'
        val isAlpha = ch in 'a'..'z' || ch in 'A'..'Z'
        if (!isAlpha && !isDigit) return raw.trim()
        if (isDigit) {
            if (++digitRun >= 6) return raw.trim()
        } else {
            digitRun = 0
        }
        if (sb.length < OP_TRACER_MAX_TAG_LEN) {
            sb.append(ch)
            prevUnderscore = false
        }
    }
    while (sb.isNotEmpty() && sb[sb.length - 1] == '_') {
        sb.deleteCharAt(sb.length - 1)
    }
    return sb.toString().ifEmpty { raw.trim() }
}

/** 跨批合并 `p50_ms` 时按有效样本量加权近似，避免后批小样本直接覆盖大样本中位数。 */
fun weightedMergeP50(
    existingP50: Double,
    existingCount: Long,
    incomingP50: Double,
    incomingCount: Long,
): Double {
    val p1 = sanitizeNonNegDouble(existingP50)
    val p2 = sanitizeNonNegDouble(incomingP50)
    val w1 = if (p1 > 0.0 && existingCount > 0L) existingCount else 0L
    val w2 = if (p2 > 0.0 && incomingCount > 0L) incomingCount else 0L
    return when {
        w1 > 0L && w2 > 0L -> (p1 * w1 + p2 * w2) / (w1 + w2)
        w2 > 0L -> p2
        w1 > 0L -> p1
        else -> max(p1, p2)
    }
}

/** 合并两个非负最小耗时（忽略缺失值 `0.0`）。 */
fun mergePositiveMin(a: Double, b: Double): Double {
    val sa = sanitizeNonNegDouble(a)
    val sb = sanitizeNonNegDouble(b)
    return when {
        sa > 0.0 && sb > 0.0 -> min(sa, sb)
        sa > 0.0 -> sa
        else -> sb
    }
}

private fun normalizedModelBucketKey(entry: ModelTimingSummary): String =
    "${entry.task}|${entry.action}|${normalizeOpTracerModelTag(entry.model)}"

private fun sanitizeSingleLine(raw: String, maxLen: Int): String =
    raw.replace("\r\n", " ")
        .replace('\r', ' ')
        .replace('\n', ' ')
        .trim()
        .take(maxLen)
