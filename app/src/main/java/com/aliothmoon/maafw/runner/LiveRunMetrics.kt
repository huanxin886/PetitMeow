package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.aggregator.AggregatorShopScanBridge
import com.aliothmoon.maafw.cooking.CookingBackpackStore
import com.aliothmoon.maafw.cooking.CookingScanBridge
import com.aliothmoon.maafw.cooking.DishDisposalScanBridge
import com.aliothmoon.maafw.cooking.NO_STAR_LEVEL
import com.aliothmoon.maafw.cooking.UnresolvedIngredientStack
import io.github.huanxin886.petitmeow.core.json.AppJson
import com.aliothmoon.maafw.redeem.RedeemCodeSyncBus
import com.aliothmoon.maafw.notification.NotificationRuntimeEvent
import com.aliothmoon.maafw.notification.NotificationRuntimeEventBus
import com.aliothmoon.maafw.stats.AccountScopedStatsBus
import com.aliothmoon.maafw.stats.AlbumProgressBus
import com.aliothmoon.maafw.stats.FishingStatsBus
import com.aliothmoon.maafw.stats.HarvestStatsBus
import com.aliothmoon.maafw.stats.NeighborReportBus
import com.aliothmoon.maafw.stats.PHASE_NEIGHBOR_DAILY_REPORT
import com.aliothmoon.maafw.stats.PHASE_NEIGHBOR_PREF_SCAN_RESULT
import io.github.huanxin886.petitmeow.core.logging.FishingFunnelSummary
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_EVENT_FISHING_FUNNEL
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_EVENT_NAMES
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_EVENT_ROUND_METRICS
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_EVENT_TASK_TIMING
import io.github.huanxin886.petitmeow.core.logging.OpTimingAggregator
import io.github.huanxin886.petitmeow.core.logging.OpTimingEntry
import io.github.huanxin886.petitmeow.core.logging.RoundTimingSnapshot
import io.github.huanxin886.petitmeow.core.logging.TraceContext
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.doubleOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.longOrNull
import timber.log.Timber
import java.util.Locale
import kotlin.math.floor

/** Prefix for structured agent telemetry metric lines emitted on stdout (`@@PETIT:METRIC@@ <json>`). */
const val PETIT_METRIC_PREFIX = "@@PETIT:METRIC@@"

private val METRIC_JSON = AppJson.Lenient

private val KNOWN_METRIC_KEYS = setOf(
    "phase",
    "fps",
    "gate_ms",
    "bite_cc",
    "sigma_xy",
    "targets_done",
    "targets_total",
    "reprobes",
    "revision",
    "island_id",
    "error_code",
    "task",
    "step_count",
    "counters",
    "match_scores",
)

/** Sliding-window FPS statistics computed with linear-interpolated percentiles. */
data class FpsStats(
    val current: Double = 0.0,
    val avg: Double = 0.0,
    val p50: Double = 0.0,
    val p95: Double = 0.0,
    val sampleCount: Int = 0,
) {
    val hasSamples: Boolean get() = sampleCount > 0
}

/**
 * Bounded sliding window tracker for exact FPS average, P50, and P95 calculations.
 * Rejects non-finite, negative, or unrealistically large (> 240 FPS) samples.
 */
class SlidingFpsTracker(
    private val windowSize: Int = DEFAULT_WINDOW_SIZE,
) {
    private val safeWindow = windowSize.coerceAtLeast(1)
    private val samples = ArrayDeque<Double>(safeWindow)
    private var lastSample: Double = 0.0

    fun record(fps: Double) {
        if (!fps.isFinite() || fps < 0.0 || fps > MAX_VALID_FPS) return
        lastSample = fps
        if (samples.size >= safeWindow) {
            samples.removeFirst()
        }
        samples.addLast(fps)
    }

    fun reset() {
        samples.clear()
        lastSample = 0.0
    }

    fun snapshot(): FpsStats {
        if (samples.isEmpty()) return FpsStats()
        val sorted = samples.toDoubleArray()
        sorted.sort()
        val sum = sorted.sum()
        val n = sorted.size
        return FpsStats(
            current = lastSample,
            avg = sum / n,
            p50 = percentileLinear(sorted, 0.50),
            p95 = percentileLinear(sorted, 0.95),
            sampleCount = n,
        )
    }

    companion object {
        const val DEFAULT_WINDOW_SIZE = 120
        internal const val MAX_VALID_FPS = 240.0

        /** Linear-interpolated percentile over a non-empty ascending sorted array. */
        internal fun percentileLinear(sorted: DoubleArray, p: Double): Double {
            if (sorted.isEmpty()) return 0.0
            if (sorted.size == 1) return sorted[0]
            val clamped = p.coerceIn(0.0, 1.0)
            val pos = clamped * (sorted.size - 1)
            val lo = floor(pos).toInt().coerceIn(0, sorted.lastIndex)
            val hi = (lo + 1).coerceIn(0, sorted.lastIndex)
            val frac = pos - lo
            return sorted[lo] + (sorted[hi] - sorted[lo]) * frac
        }
    }
}

/** Parsed payload from a single `@@PETIT:METRIC@@ <json>` stdout line. */
data class ParsedMetricPayload(
    val phase: String? = null,
    val fps: Double? = null,
    val gateMs: Double? = null,
    val biteCc: Double? = null,
    val sigmaXy: Double? = null,
    val targetsDone: Int? = null,
    val targetsTotal: Int? = null,
    val reprobes: Int? = null,
    val revision: Long? = null,
    val islandId: String? = null,
    val errorCode: String? = null,
    val task: String? = null,
    val stepCount: Int? = null,
    val counters: Map<String, Double> = emptyMap(),
    val matchScores: Map<String, Double> = emptyMap(),
    val extras: Map<String, String> = emptyMap(),
    val rawJson: String? = null,
)

/**
 * Returns true if [line] is a single stdout line carrying the `@@PETIT:METRIC@@` prefix.
 * Malformed JSON bodies still return true so raw metric lines never spam user-visible logs.
 */
fun isPetitMetricLine(line: String): Boolean {
    if ('\n' in line || '\r' in line) return false
    if (!line.startsWith(PETIT_METRIC_PREFIX)) return false
    if (line.length == PETIT_METRIC_PREFIX.length) return true
    return line[PETIT_METRIC_PREFIX.length].isWhitespace()
}

/**
 * Parses a single `@@PETIT:METRIC@@ <json>` stdout line into [ParsedMetricPayload].
 * Returns null if the line lacks the prefix or does not contain a valid JSON object.
 */
fun parsePetitMetricLine(line: String): ParsedMetricPayload? {
    if (!isPetitMetricLine(line)) return null
    val rawJson = line.substring(PETIT_METRIC_PREFIX.length).trim()
    if (rawJson.isEmpty() || !rawJson.startsWith('{')) return null
    val obj = runCatching { METRIC_JSON.parseToJsonElement(rawJson) }.getOrNull() as? JsonObject
        ?: return null

    val counters = LinkedHashMap<String, Double>()
    (obj["counters"] as? JsonObject)?.forEach { (k, v) ->
        val num = (v as? JsonPrimitive)?.doubleOrNull
        if (k.isNotBlank() && num != null && num.isFinite()) {
            counters[k] = num
        }
    }

    val matchScores = LinkedHashMap<String, Double>()
    (obj["match_scores"] as? JsonObject)?.forEach { (k, v) ->
        val num = (v as? JsonPrimitive)?.doubleOrNull
        if (k.isNotBlank() && num != null && num.isFinite()) {
            matchScores[k] = num
        }
    }

    val eventName = obj.nonBlankString("event")
    val isOpTimingEvent = eventName in OP_TIMING_EVENT_NAMES

    val extras = LinkedHashMap<String, String>()
    obj.forEach { (k, v) ->
        if (k in KNOWN_METRIC_KEYS || k.isBlank()) return@forEach
        val prim = v as? JsonPrimitive ?: return@forEach
        if (!prim.isString) {
            // 显式捕获 JSON 布尔值（如 is_radiant / is_new / is_gold_shadow）落入 extras，避免被数值分支跳过或歧义处理
            val boolVal = prim.booleanOrNull
            if (boolVal != null) {
                extras[k] = boolVal.toString()
                return@forEach
            }
            val num = prim.doubleOrNull
            if (num != null && num.isFinite()) {
                // 操作耗时与漏斗事件的顶层数值字段走强类型 JSON 解码，绝不落入通用 counters 污染业务计数
                if (isOpTimingEvent) {
                    if (k.startsWith("metric_") || k == "task_attempt" || k == "taskAttempt" || k == "round_index") {
                        prim.contentOrNull?.takeIf(String::isNotBlank)?.let { extras[k] = it }
                    }
                } else {
                    counters[k] = num
                }
                return@forEach
            }
        }
        prim.contentOrNull?.takeIf(String::isNotBlank)?.let { extras[k] = it }
    }

    val biteCc = obj.finiteDouble("bite_cc")
    if (biteCc != null && "bite_cc" !in matchScores) matchScores["bite_cc"] = biteCc

    return ParsedMetricPayload(
        phase = obj.nonBlankString("phase"),
        fps = obj.finiteDouble("fps"),
        gateMs = obj.finiteDouble("gate_ms"),
        biteCc = biteCc,
        sigmaXy = obj.finiteDouble("sigma_xy"),
        targetsDone = obj.intValue("targets_done"),
        targetsTotal = obj.intValue("targets_total"),
        reprobes = obj.intValue("reprobes"),
        revision = obj.longValue("revision"),
        islandId = obj.nonBlankString("island_id"),
        errorCode = obj.nonBlankString("error_code"),
        task = obj.nonBlankString("task"),
        stepCount = obj.intValue("step_count"),
        counters = counters,
        matchScores = matchScores,
        extras = extras,
        rawJson = rawJson,
    )
}

/** 单次抛竿/鱼获实时结果记录（供悬浮窗实时调试面板展示最近 N 次抛竿）。 */
data class RecentCastResult(
    val timestampMs: Long,
    val outcome: String,
    val fishName: String? = null,
    val isRadiant: Boolean = false,
)

/** Immutable snapshot of live execution telemetry consumed by UI strips and diagnostics. */
data class LiveRunMetricsSnapshot(
    val runId: String? = null,
    val activeTaskName: String? = null,
    val activeTaskLabel: String? = null,
    val phase: String? = null,
    val phaseStartedAtMs: Long = 0L,
    val startedAtMs: Long = 0L,
    val updatedAtMs: Long = 0L,
    val fps: FpsStats = FpsStats(),
    val gateMs: Double? = null,
    val biteCc: Double? = null,
    val sigmaXy: Double? = null,
    val targetsDone: Int? = null,
    val targetsTotal: Int? = null,
    val reprobes: Int? = null,
    val revision: Long? = null,
    val islandId: String? = null,
    val errorCode: String? = null,
    val stepCount: Int = 0,
    val counters: Map<String, Double> = emptyMap(),
    val matchScores: Map<String, Double> = emptyMap(),
    // 包含父子重叠阶段耗时，各阶段不可直接相加；默认仅在本地使用。
    val routeTimingCounters: Map<String, Double> = emptyMap(),
    val modelTimings: List<ModelTimingEntry> = emptyList(),
    val modelEpNotes: List<String> = emptyList(),
    val recentCastResults: List<RecentCastResult> = emptyList(),
    val lastRoundTiming: RoundTimingSnapshot? = null,
    val slowRounds: List<RoundTimingSnapshot> = emptyList(),
    val taskOpTimings: List<OpTimingEntry> = emptyList(),
    val fishingFunnel: FishingFunnelSummary? = null,
    val totalRounds: Int = 0,
    val traceId: String? = null,
    val spanId: String? = null,
) {
    val hasMetrics: Boolean
        get() = fps.hasSamples ||
            phase != null ||
            stepCount > 0 ||
            targetsTotal != null ||
            counters.isNotEmpty() ||
            routeTimingCounters.isNotEmpty() ||
            modelTimings.isNotEmpty() ||
            lastRoundTiming != null ||
            taskOpTimings.isNotEmpty() ||
            fishingFunnel != null ||
            matchScores.isNotEmpty() ||
            errorCode != null

    /** Returns the highest-signal active vision match score for compact strip rendering. */
    fun primaryMatchScore(): Pair<String, Double>? = when {
        biteCc != null -> "bite_cc" to biteCc
        matchScores.isNotEmpty() -> matchScores.entries.last().toPair()
        else -> null
    }

    companion object {
        val EMPTY = LiveRunMetricsSnapshot()
    }
}

/**
 * Thread-safe accumulator merging `@@PETIT:METRIC@@` lines, runner lifecycle ticks,
 * and FPS sliding samples into a reactive [StateFlow].
 */
class LiveRunMetricsAccumulator(
    windowSize: Int = SlidingFpsTracker.DEFAULT_WINDOW_SIZE,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    private val lock = Any()
    private val fpsTracker = SlidingFpsTracker(windowSize)
    /** 来自显示监控（`GameFpsWatcher`）的真实游戏帧率采样；仅在 Agent 未主动上报自身 FPS 时作为回落源。 */
    private val observedFpsTracker = SlidingFpsTracker(windowSize)
    private val counters = LinkedHashMap<String, Double>()
    private val matchScores = LinkedHashMap<String, Double>()
    private val opTimingAggregator = OpTimingAggregator()
    private val modelEpNotes = LinkedHashMap<String, String>()
    private val recentCasts = ArrayDeque<RecentCastResult>(MAX_RECENT_CASTS)
    private var current = LiveRunMetricsSnapshot.EMPTY

    private val _state = MutableStateFlow(LiveRunMetricsSnapshot.EMPTY)
    val state: StateFlow<LiveRunMetricsSnapshot> = _state.asStateFlow()

    fun beginRun(
        runId: String,
        startedAtMs: Long = clock(),
        traceId: String? = null,
        spanId: String? = null,
    ) {
        synchronized(lock) {
            fpsTracker.reset()
            observedFpsTracker.reset()
            counters.clear()
            matchScores.clear()
            opTimingAggregator.reset()
            modelEpNotes.clear()
            recentCasts.clear()
            current = LiveRunMetricsSnapshot(
                runId = runId,
                startedAtMs = startedAtMs,
                updatedAtMs = startedAtMs,
                traceId = TraceContext.sanitizeTraceId(traceId),
                spanId = TraceContext.sanitizeSpanId(spanId),
            )
            _state.value = current
        }
    }

    fun onTaskStarted(taskName: String, taskLabel: String? = null) {
        synchronized(lock) {
            val now = clock()
            counters.clear()
            matchScores.clear()
            opTimingAggregator.resetForTask()
            recentCasts.clear()
            current = current.copy(
                activeTaskName = taskName,
                activeTaskLabel = taskLabel?.takeIf(String::isNotBlank) ?: taskName,
                phase = null,
                phaseStartedAtMs = 0L,
                startedAtMs = if (current.startedAtMs == 0L) now else current.startedAtMs,
                updatedAtMs = now,
                gateMs = null,
                biteCc = null,
                sigmaXy = null,
                targetsDone = null,
                targetsTotal = null,
                reprobes = null,
                errorCode = null,
                stepCount = 0,
                counters = emptyMap(),
                matchScores = emptyMap(),
                routeTimingCounters = emptyMap(),
                modelTimings = emptyList(),
                recentCastResults = emptyList(),
                lastRoundTiming = null,
                slowRounds = emptyList(),
                taskOpTimings = emptyList(),
                fishingFunnel = null,
                totalRounds = 0,
            )
            _state.value = current
        }
    }

    fun onStepIncrement() {
        synchronized(lock) {
            val now = clock()
            current = current.copy(
                stepCount = current.stepCount + 1,
                updatedAtMs = now,
            )
            _state.value = current
        }
    }

    /** 实时注入原生 Pipeline 节点操作耗时（识别/动作/等待），遇到 C++ `task_timing` 自动让位不双计。 */
    fun recordNativeOpSample(
        cat: String,
        tag: String,
        durationMs: Double,
        isError: Boolean = false,
        countDelta: Long = 1L,
    ) {
        synchronized(lock) {
            opTimingAggregator.recordOpSample(cat, tag, durationMs, isError, countDelta)
            publishOpTimingLocked()
        }
    }

    /** 实时累计原生 Pipeline 节点总耗时与完成轮次，驱动实时调试面板与 U3 通知摘要。 */
    fun recordNativePipelineElapsed(elapsedMs: Double, roundDelta: Int = 0) {
        synchronized(lock) {
            opTimingAggregator.recordNativePipelineElapsed(elapsedMs, roundDelta)
            publishOpTimingLocked()
        }
    }

    private fun publishOpTimingLocked() {
        val now = clock()
        val timingSnap = opTimingAggregator.snapshot()
        current = current.copy(
            lastRoundTiming = timingSnap.lastRound,
            slowRounds = timingSnap.slowRounds,
            taskOpTimings = timingSnap.opTimings,
            modelTimings = timingSnap.modelTimings.map { it.toModelTimingEntry() },
            fishingFunnel = timingSnap.fishingFunnel,
            totalRounds = timingSnap.totalRounds,
            startedAtMs = if (current.startedAtMs == 0L) now else current.startedAtMs,
            updatedAtMs = now,
        )
        _state.value = current
    }

    /**
     * 记录来自显示监控的真实游戏观测帧率（正有限值且不超上限）；
     * 当常规 Agent `@@PETIT:METRIC@@` FPS 样本为空时自动作为实时快照与运行报告的 FPS 统计源，
     * 一旦 Agent 上报自身算法 FPS 则优先保留算法 FPS，不互相混染。
     */
    fun recordObservedFps(fps: Double, expectedRunId: String? = null) {
        if (!fps.isFinite() || fps <= 0.0 || fps > SlidingFpsTracker.MAX_VALID_FPS) return
        synchronized(lock) {
            if (expectedRunId != null && current.runId != expectedRunId) return
            observedFpsTracker.record(fps)
            if (!fpsTracker.snapshot().hasSamples) {
                val now = clock()
                current = current.copy(
                    fps = observedFpsTracker.snapshot(),
                    startedAtMs = if (current.startedAtMs == 0L) now else current.startedAtMs,
                    updatedAtMs = now,
                )
                _state.value = current
            }
        }
    }

    /** Consumes a single stdout line; returns true if the line was a `@@PETIT:METRIC@@` line. */
    fun onAgentStdoutLine(line: String): Boolean {
        if (!isPetitMetricLine(line)) return false
        parsePetitMetricLine(line)?.let(::mergeMetric)
        return true
    }

    fun mergeMetric(payload: ParsedMetricPayload) {
        synchronized(lock) {
            val now = clock()
            when (val eventName = payload.extras["event"]) {
                OP_TIMING_EVENT_ROUND_METRICS,
                OP_TIMING_EVENT_TASK_TIMING,
                OP_TIMING_EVENT_FISHING_FUNNEL,
                -> {
                    if (!consumeOpTimingPayload(opTimingAggregator, eventName, payload)) return
                    val timingSnap = opTimingAggregator.snapshot()
                    val payloadTraceId = TraceContext.sanitizeTraceId(payload.extras["trace_id"])
                    val payloadSpanId = TraceContext.sanitizeSpanId(payload.extras["span_id"])
                    current = current.copy(
                        lastRoundTiming = timingSnap.lastRound,
                        slowRounds = timingSnap.slowRounds,
                        taskOpTimings = timingSnap.opTimings,
                        modelTimings = timingSnap.modelTimings.map { it.toModelTimingEntry() },
                        fishingFunnel = timingSnap.fishingFunnel,
                        totalRounds = timingSnap.totalRounds,
                        traceId = current.traceId ?: payloadTraceId,
                        spanId = current.spanId ?: payloadSpanId,
                        startedAtMs = if (current.startedAtMs == 0L) now else current.startedAtMs,
                        updatedAtMs = now,
                    )
                    _state.value = current
                    return
                }
                "route_phase_snapshot", "route_stall_end" -> {
                    if (current.runId == null) return
                    val fullSnapshot = payload.toRouteTimingSnapshot()
                    if (fullSnapshot.isEmpty()) return
                    current = current.copy(routeTimingCounters = fullSnapshot, updatedAtMs = now)
                    _state.value = current
                    return
                }
                "route_stall_begin" -> return
                MODEL_INFERENCE_SUMMARY_EVENT -> {
                    val entry = payload.toModelTimingEntry() ?: return
                    opTimingAggregator.recordModelInferenceSummary(entry.toSummary())
                    val epNote = if (isModelEpMetricEvent(payload)) {
                        formatModelEpMetricNote(payload) ?: entry.toModelEpNoteOrNull()
                    } else {
                        entry.toModelEpNoteOrNull()
                    }
                    epNote?.let(::recordModelEpNoteLocked)
                    current = current.copy(
                        modelTimings = opTimingAggregator.snapshot().modelTimings.map { it.toModelTimingEntry() },
                        modelEpNotes = modelEpNotes.values.toList(),
                        startedAtMs = if (current.startedAtMs == 0L) now else current.startedAtMs,
                        updatedAtMs = now,
                    )
                    _state.value = current
                    return
                }
            }
            if (isModelEpMetricEvent(payload)) {
                val note = formatModelEpMetricNote(payload) ?: return
                recordModelEpNoteLocked(note)
                current = current.copy(
                    modelEpNotes = modelEpNotes.values.toList(),
                    startedAtMs = if (current.startedAtMs == 0L) now else current.startedAtMs,
                    updatedAtMs = now,
                )
                _state.value = current
                return
            }
            payload.fps?.let(fpsTracker::record)
            val prevEscaped = counters["escaped"] ?: 0.0
            val prevBiteTo = counters["bite_timeouts"] ?: 0.0
            val prevReelTo = counters["reel_timeouts"] ?: 0.0
            val prevTimeouts = counters["timeouts"] ?: 0.0
            if (payload.counters.isNotEmpty()) {
                payload.counters.forEach { (k, v) ->
                    if (counters.size < MAX_MAP_ENTRIES || k in counters) {
                        counters[k] = v
                    }
                }
            }
            recordCastOutcomeLocked(
                payload = payload,
                nowMs = now,
                prevEscaped = prevEscaped,
                prevBiteTo = prevBiteTo,
                prevReelTo = prevReelTo,
                prevTimeouts = prevTimeouts,
            )
            if (payload.matchScores.isNotEmpty()) {
                payload.matchScores.forEach { (k, v) ->
                    if (matchScores.size < MAX_MAP_ENTRIES || k in matchScores) {
                        matchScores[k] = v
                    }
                }
            }
            val nextPhase = payload.phase
                ?.takeUnless { it.trim().lowercase(Locale.ROOT) in NON_STAGE_METRIC_PHASES }
                ?: current.phase
            val nextPhaseStartedAt = when {
                nextPhase == null -> 0L
                nextPhase != current.phase || current.phaseStartedAtMs == 0L -> now
                else -> current.phaseStartedAtMs
            }
            current = current.copy(
                activeTaskName = current.activeTaskName ?: payload.task,
                phase = nextPhase,
                phaseStartedAtMs = nextPhaseStartedAt,
                startedAtMs = if (current.startedAtMs == 0L) now else current.startedAtMs,
                updatedAtMs = now,
                fps = if (payload.fps != null) fpsTracker.snapshot() else current.fps,
                gateMs = payload.gateMs ?: current.gateMs,
                biteCc = payload.biteCc ?: current.biteCc,
                sigmaXy = payload.sigmaXy ?: current.sigmaXy,
                targetsDone = payload.targetsDone ?: current.targetsDone,
                targetsTotal = payload.targetsTotal ?: current.targetsTotal,
                reprobes = payload.reprobes ?: current.reprobes,
                revision = payload.revision ?: current.revision,
                islandId = payload.islandId ?: current.islandId,
                errorCode = payload.errorCode ?: current.errorCode,
                stepCount = payload.stepCount ?: current.stepCount,
                counters = counters.toMap(),
                matchScores = matchScores.toMap(),
                recentCastResults = recentCasts.toList(),
            )
            _state.value = current
        }
    }

    private fun recordModelEpNoteLocked(note: String) {
        val key = modelEpNoteIdentityKey(note)
        if (key in modelEpNotes) {
            // 同语义键原地更新最新耗时，避免冷重载抖动刷满 32 槽并保持原始插入顺序。
            modelEpNotes[key] = note
            return
        }
        if (modelEpNotes.size >= MAX_MODEL_EP_NOTES) {
            val evictKey = modelEpNotes.entries.firstOrNull { !isHighPriorityModelEpNote(it.value) }?.key
                ?: if (isHighPriorityModelEpNote(note)) modelEpNotes.keys.firstOrNull() else null
            if (evictKey == null) return
            modelEpNotes.remove(evictKey)
        }
        modelEpNotes[key] = note
    }

    private fun recordCastOutcomeLocked(
        payload: ParsedMetricPayload,
        nowMs: Long,
        prevEscaped: Double,
        prevBiteTo: Double,
        prevReelTo: Double,
        prevTimeouts: Double,
    ) {
        fun pushCast(entry: RecentCastResult) {
            if (recentCasts.size >= MAX_RECENT_CASTS) {
                recentCasts.removeFirst()
            }
            recentCasts.addLast(entry)
        }

        val explicitResult = payload.extras["cast_result"]?.trim()?.takeIf(String::isNotEmpty)
        if (explicitResult != null) {
            pushCast(
                RecentCastResult(
                    timestampMs = nowMs,
                    outcome = explicitResult,
                    fishName = payload.extras["fish_name"]?.trim()?.takeIf(String::isNotEmpty),
                    isRadiant = payload.extras["is_radiant"] == "true",
                ),
            )
            return
        }

        val dEscaped = ((counters["escaped"] ?: prevEscaped) - prevEscaped).toInt().coerceIn(0, MAX_RECENT_CASTS)
        val dBiteTo = ((counters["bite_timeouts"] ?: prevBiteTo) - prevBiteTo).toInt().coerceIn(0, MAX_RECENT_CASTS)
        val dReelTo = ((counters["reel_timeouts"] ?: prevReelTo) - prevReelTo).toInt().coerceIn(0, MAX_RECENT_CASTS)
        val dGenericTo = if (dBiteTo == 0 && dReelTo == 0) {
            ((counters["timeouts"] ?: prevTimeouts) - prevTimeouts).toInt().coerceIn(0, MAX_RECENT_CASTS)
        } else {
            0
        }
        repeat(dEscaped) { pushCast(RecentCastResult(nowMs, "escaped")) }
        repeat(dBiteTo) { pushCast(RecentCastResult(nowMs, "bite_timeout")) }
        repeat(dReelTo) { pushCast(RecentCastResult(nowMs, "reel_timeout")) }
        repeat(dGenericTo) { pushCast(RecentCastResult(nowMs, "timeout")) }

        if (payload.phase == "fish_catch") {
            pushCast(
                RecentCastResult(
                    timestampMs = nowMs,
                    outcome = "catch",
                    fishName = payload.extras["fish_name"]?.trim()?.takeIf(String::isNotEmpty),
                    isRadiant = payload.extras["is_radiant"] == "true",
                ),
            )
        }
    }

    fun reset() {
        synchronized(lock) {
            fpsTracker.reset()
            observedFpsTracker.reset()
            counters.clear()
            matchScores.clear()
            opTimingAggregator.reset()
            modelEpNotes.clear()
            recentCasts.clear()
            current = LiveRunMetricsSnapshot.EMPTY
            _state.value = current
        }
    }

    fun snapshot(): LiveRunMetricsSnapshot = synchronized(lock) { current }

    private companion object {
        const val MAX_MAP_ENTRIES = 32
        const val MAX_RECENT_CASTS = 8
        const val MAX_MODEL_EP_NOTES = 32
        // 仅用于账本/账号/重置等侧信道同步的瞬时协议事件，不应覆盖界面展示的当前任务阶段。
        val NON_STAGE_METRIC_PHASES = setOf(
            "cast_result",
            "fish_session_meta",
            "account_uid",
            "account_uid_detected",
            "harvest_session_start",
            "harvest_session_progress",
            "harvest_session_end",
            "harvest_session_reset",
            "redeem_account",
            CookingBackpackSyncBus.PHASE_INVENTORY_SYNC,
            CookingBackpackSyncBus.PHASE_CONSUMED,
            BackpackSyncBus.PHASE_BACKPACK_SCAN_SYNC,
            BackpackSyncBus.PHASE_CRAFT_QUEUE_SYNC,
            AggregatorShopScanBridge.EVENT_SHOP_ITEM_SCAN_RESULT,
            DishDisposalScanBridge.PHASE_SCAN_RESULT,
            DishDisposalScanBridge.PHASE_SCAN_PROGRESS,
            DishDisposalScanBridge.PHASE_PRESELECT_RESULT,
            PHASE_NEIGHBOR_DAILY_REPORT,
            PHASE_NEIGHBOR_PREF_SCAN_RESULT,
            "furniture_dyeing_result",
        ) + CookingScanBridge.HANDLED_PHASES
    }
}

/**
 * Process-scoped default metrics bus linking [RunLogComposer], [com.aliothmoon.maafw.telemetry.TelemetryController],
 * and the Tasks workspace live progress strip without requiring mandatory DI changes.
 */
object LiveRunMetricsBus {
    val default = LiveRunMetricsAccumulator()
    val state: StateFlow<LiveRunMetricsSnapshot> get() = default.state

    fun recordMetric(payload: ParsedMetricPayload) {
        if (payload.extras["event"] in OP_TIMING_EVENT_NAMES) return
        // 由有序 runner 事件收集器（TelemetryController）按实例/尝试归并实时指标，避免迟到批次污染状态。
        AccountScopedStatsBus.onMetric(payload)
        FishingStatsBus.onMetric(payload)
        HarvestStatsBus.onMetric(payload)
        com.aliothmoon.maafw.stats.PickupStatsBus.onMetric(payload)
        AlbumProgressBus.onMetric(payload)
        RedeemCodeSyncBus.onMetric(payload)
        CookingBackpackSyncBus.onMetric(payload)
        BackpackSyncBus.onMetric(payload)
        AggregatorShopScanBridge.onMetric(payload)
        DishDisposalScanBridge.onMetric(payload)
        CookingScanBridge.onMetric(payload)
        NeighborReportBus.onMetric(payload)
        dispatchNotificationRuntimeEvent(payload)
    }

    private fun dispatchNotificationRuntimeEvent(payload: ParsedMetricPayload) {
        when (payload.phase) {
            "fishing_no_catch_alert" -> {
                val task = payload.task?.takeIf(String::isNotBlank) ?: payload.extras["task"].orEmpty()
                val mode = payload.extras["mode"].orEmpty()
                val active = payload.extras["active"]?.equals("true", ignoreCase = true) ?: false
                val cycle = payload.extras["cycle"]?.toIntOrNull()
                    ?: payload.counters["cycle"]?.toInt()
                    ?: 0
                val elapsedS = payload.extras["elapsed_s"]?.toDoubleOrNull()?.toInt()
                    ?: payload.counters["elapsed_s"]?.toInt()
                    ?: 0
                NotificationRuntimeEventBus.emit(
                    NotificationRuntimeEvent.NoCatchAlert(
                        task = task,
                        mode = mode,
                        active = active,
                        cycle = cycle,
                        elapsedSeconds = elapsedS,
                    ),
                )
            }

            "fishing_radiant_catch" -> {
                val task = payload.task?.takeIf(String::isNotBlank) ?: payload.extras["task"].orEmpty()
                val mode = payload.extras["mode"].orEmpty()
                val fishName = payload.extras["fish_name"].orEmpty()
                val castIndex = payload.extras["cast_index"]?.toIntOrNull()
                    ?: payload.counters["cast_index"]?.toInt()
                    ?: 0
                NotificationRuntimeEventBus.emit(
                    NotificationRuntimeEvent.RadiantCatch(
                        task = task,
                        mode = mode,
                        fishName = fishName,
                        castIndex = castIndex,
                    ),
                )
            }

            "woodcutting_progress" -> {
                val task = payload.task?.takeIf(String::isNotBlank) ?: payload.extras["task"].orEmpty()
                val count = payload.extras["count"]?.toIntOrNull()
                    ?: payload.counters["count"]?.toInt()
                    ?: 0
                val unit = payload.extras["unit"].orEmpty().ifBlank { "confirmed" }
                NotificationRuntimeEventBus.emit(
                    NotificationRuntimeEvent.WoodcuttingProgress(
                        task = task,
                        count = count,
                        unit = unit,
                    ),
                )
            }
        }
    }
}

/**
 * 进程级做菜背包实时同步总线：消费 C++ 侧发出的 `cooking_inventory_sync` 与 `cooking_consumed` 指标，
 * 从 `rawJson` 解析嵌套对象并写回当前活跃账号的 [CookingBackpackStore]（跟随账号分账目录自动切换）。
 */
object CookingBackpackSyncBus {
    const val PHASE_INVENTORY_SYNC = "cooking_inventory_sync"
    const val PHASE_CONSUMED = "cooking_consumed"
    const val MODE_REPLACE = "replace"
    const val MODE_MERGE = "merge"

    private val lock = Any()

    @Volatile
    private var storeProvider: (() -> CookingBackpackStore?)? = null

    fun initialize(provider: () -> CookingBackpackStore?) {
        synchronized(lock) {
            storeProvider = provider
        }
    }

    /** 仅供单元测试隔离复位，严禁生产代码调用。 */
    internal fun resetForTest() {
        synchronized(lock) {
            storeProvider = null
        }
    }

    fun onMetric(payload: ParsedMetricPayload) {
        val phase = payload.phase?.trim()?.lowercase(Locale.ROOT) ?: return
        if (phase != PHASE_INVENTORY_SYNC && phase != PHASE_CONSUMED) return
        val store = storeProvider?.invoke() ?: return
        val raw = payload.rawJson?.takeIf(String::isNotBlank) ?: return
        val obj = try {
            METRIC_JSON.parseToJsonElement(raw) as? JsonObject
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.w(e, "CookingBackpackSyncBus: invalid JSON for phase=%s", phase)
            return
        } ?: return

        try {
            when (phase) {
                PHASE_INVENTORY_SYNC -> handleInventorySync(store, obj)
                PHASE_CONSUMED -> handleConsumed(store, obj)
            }
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.w(e, "CookingBackpackSyncBus: failed to apply phase=%s", phase)
        }
    }

    private fun handleInventorySync(store: CookingBackpackStore, obj: JsonObject) {
        when (val mode = obj.nonBlankString("mode")?.lowercase(Locale.ROOT)) {
            MODE_REPLACE -> {
                val itemsObj = obj["items"] as? JsonObject
                if (itemsObj == null) {
                    Timber.w("CookingBackpackSyncBus: replace event missing items object")
                    return
                }
                val complete = (obj["complete"] as? JsonPrimitive)
                    ?.takeIf { !it.isString }
                    ?.booleanOrNull
                    ?: true
                val items = LinkedHashMap<String, List<Int>>()
                for ((rawId, value) in itemsObj) {
                    val id = rawId.trim()
                    if (id.isEmpty()) continue
                    val arr = value as? JsonArray
                    if (arr == null || arr.size !in 1..3) {
                        Timber.w("CookingBackpackSyncBus: skipping invalid items array for material=%s", id)
                        continue
                    }
                    val counts = ArrayList<Int>(arr.size)
                    var valid = true
                    for (el in arr) {
                        val count = (el as? JsonPrimitive)?.takeIf { !it.isString }?.intOrNull
                        if (count == null || count < 0) {
                            valid = false
                            break
                        }
                        counts.add(count)
                    }
                    if (!valid) {
                        Timber.w("CookingBackpackSyncBus: skipping negative/non-int counts for material=%s", id)
                        continue
                    }
                    items[id] = counts
                }
                val unresolved = (obj["unresolved"] as? JsonArray).orEmpty().mapNotNull { el ->
                    val uObj = el as? JsonObject ?: return@mapNotNull null
                    UnresolvedIngredientStack(
                        materialId = uObj.nonBlankString("material_id").orEmpty(),
                        stars = (uObj.intValue("stars") ?: 0).coerceIn(0, 3),
                        row = (uObj.intValue("row") ?: 0).coerceAtLeast(0),
                        col = (uObj.intValue("col") ?: 0).coerceAtLeast(0),
                        reason = uObj.nonBlankString("reason").orEmpty(),
                    )
                }
                store.replaceInventory(items = items, unresolved = unresolved, complete = complete)
                    .onFailure { err -> Timber.w(err, "CookingBackpackSyncBus: replaceInventory failed") }
            }

            MODE_MERGE -> {
                val readingsObj = obj["readings"] as? JsonObject
                if (readingsObj == null) {
                    Timber.w("CookingBackpackSyncBus: merge event missing readings object")
                    return
                }
                if (readingsObj.isEmpty()) return
                val existingIngredients = store.state.value.ingredients
                val readings = LinkedHashMap<String, Map<Int, Int>>()
                for ((rawId, value) in readingsObj) {
                    val id = rawId.trim()
                    if (id.isEmpty()) continue
                    val lvlObj = value as? JsonObject
                    if (lvlObj == null || lvlObj.isEmpty()) {
                        Timber.w("CookingBackpackSyncBus: skipping invalid readings map for material=%s", id)
                        continue
                    }
                    val parsedLevels = parseStarLevelMap(
                        materialId = id,
                        lvlObj = lvlObj,
                        requirePositive = false,
                        rejectMixedStarSchema = true,
                    ) ?: continue
                    val expectedSize = if (NO_STAR_LEVEL in parsedLevels) 1 else 3
                    val existing = existingIngredients[id]
                    if (existing != null && existing.size != expectedSize) {
                        Timber.w(
                            "CookingBackpackSyncBus: skipping star schema mismatch for material=%s (existing=%d, incoming=%d)",
                            id,
                            existing.size,
                            expectedSize,
                        )
                        continue
                    }
                    readings[id] = parsedLevels
                }
                if (readings.isEmpty()) return
                store.mergeInventoryLevels(readings)
                    .onFailure { err -> Timber.w(err, "CookingBackpackSyncBus: mergeInventoryLevels failed") }
            }

            else -> Timber.w("CookingBackpackSyncBus: ignored unknown inventory sync mode=%s", mode)
        }
    }

    private fun handleConsumed(store: CookingBackpackStore, obj: JsonObject) {
        val usedObj = obj["used"] as? JsonObject
        if (usedObj == null) {
            Timber.w("CookingBackpackSyncBus: cooking_consumed missing used object")
            return
        }
        if (usedObj.isEmpty()) return
        val used = LinkedHashMap<String, Map<Int, Int>>()
        for ((rawId, value) in usedObj) {
            val id = rawId.trim()
            if (id.isEmpty()) continue
            val lvlObj = value as? JsonObject
            if (lvlObj == null || lvlObj.isEmpty()) {
                Timber.w("CookingBackpackSyncBus: skipping invalid used map for material=%s", id)
                continue
            }
            val parsedLevels = parseStarLevelMap(
                materialId = id,
                lvlObj = lvlObj,
                requirePositive = true,
                rejectMixedStarSchema = false,
            ) ?: continue
            if (parsedLevels.isNotEmpty()) {
                used[id] = parsedLevels
            }
        }
        if (used.isEmpty()) return
        store.consumeIngredients(used)
            .onFailure { err -> Timber.w(err, "CookingBackpackSyncBus: consumeIngredients failed") }
    }

    private fun parseStarLevelMap(
        materialId: String,
        lvlObj: JsonObject,
        requirePositive: Boolean,
        rejectMixedStarSchema: Boolean,
    ): Map<Int, Int>? {
        val out = LinkedHashMap<Int, Int>()
        for ((rawStar, rawCount) in lvlObj) {
            val star = rawStar.trim().toIntOrNull()
            val count = (rawCount as? JsonPrimitive)?.takeIf { !it.isString }?.intOrNull
            if (star == null || star !in 0..3 || count == null || count < 0) {
                Timber.w(
                    "CookingBackpackSyncBus: skipping invalid star/count (%s=%s) for material=%s",
                    rawStar,
                    rawCount,
                    materialId,
                )
                return null
            }
            if (!requirePositive || count > 0) {
                out[star] = count
            }
        }
        if (rejectMixedStarSchema && NO_STAR_LEVEL in out && out.keys.any { it in 1..3 }) {
            Timber.w("CookingBackpackSyncBus: skipping mixed unstarred/starred reading for material=%s", materialId)
            return null
        }
        return out
    }
}

private fun JsonObject.nonBlankString(key: String): String? =
    (this[key] as? JsonPrimitive)?.contentOrNull?.trim()?.takeIf(String::isNotEmpty)

private fun JsonObject.finiteDouble(key: String): Double? =
    (this[key] as? JsonPrimitive)?.doubleOrNull?.takeIf(Double::isFinite)

private fun JsonObject.intValue(key: String): Int? =
    (this[key] as? JsonPrimitive)?.intOrNull

private fun JsonObject.longValue(key: String): Long? =
    (this[key] as? JsonPrimitive)?.longOrNull

/** 从 `round_metrics` 等指标载荷中提取合法非负轮次号 `round_index`。 */
internal fun ParsedMetricPayload.roundIndexOrNull(): Int? {
    extras["round_index"]?.toIntOrNull()?.takeIf { it >= 0 }?.let { return it }
    counters["round_index"]?.toInt()?.takeIf { it >= 0 }?.let { return it }
    val raw = rawJson?.takeIf(String::isNotBlank) ?: return null
    val obj = runCatching { METRIC_JSON.parseToJsonElement(raw) }.getOrNull() as? JsonObject ?: return null
    return obj.intValue("round_index")?.takeIf { it >= 0 }
}

/**
 * 将 `round_metrics` / `task_timing` / `fishing_funnel_summary` 载荷交给 [OpTimingAggregator] 消费；
 * 优先解码完整 `rawJson`，并兼容无 `rawJson` 的纯单测构造载荷。
 */
internal fun consumeOpTimingPayload(
    aggregator: OpTimingAggregator,
    eventName: String,
    payload: ParsedMetricPayload,
): Boolean {
    val raw = payload.rawJson
    if (!raw.isNullOrBlank()) {
        return aggregator.consumeEventJson(eventName, raw)
    }
    if (eventName == OP_TIMING_EVENT_FISHING_FUNNEL) {
        fun intField(key: String): Int =
            payload.counters[key]?.toInt() ?: payload.extras[key]?.toIntOrNull() ?: 0
        aggregator.recordFishingFunnel(
            FishingFunnelSummary(
                task = payload.task.orEmpty(),
                casts = intField("casts"),
                catches = intField("catches"),
                preBiteEscape = intField("pre_bite_escape"),
                hookedLost = intField("hooked_lost"),
                emptyCasts = intField("empty_casts"),
                verifyRejects = intField("verify_rejects"),
                aimCancels = intField("aim_cancels"),
            ),
        )
        return true
    }
    return false
}
