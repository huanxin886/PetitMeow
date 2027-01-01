package com.aliothmoon.maafw.stats

import io.github.huanxin886.petitmeow.core.json.AppJson
import java.time.Instant
import java.time.LocalDate
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import kotlin.math.pow
import kotlin.math.round
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json

const val FISHING_STATS_SCHEMA_VERSION = 1

/** 游戏内每日 06:00 刷新，与桌面端 `daily.clock.server_day_key` 对齐。 */
const val GAME_DAY_RESET_HOUR = 6L

val FishingStatsJson: Json = AppJson.DefaultEncoded

/** 钓鱼模式枚举，[wire] 与 C++ `@@PETIT:METRIC@@` 及桌面端保持一致。 */
@Serializable
enum class FishingMode(val wire: String) {
    COASTAL("coastal"),
    RIVER("river"),
    BAZAAR_BRIDGE("bazaar_bridge"),
    POND("pond"),
    SIX_POND("six_pond"),
    SPOT("spot"),
    ASSIST("assist");

    companion object {
        fun fromWire(raw: String?): FishingMode = when (raw?.trim()?.lowercase()) {
            "coastal", "coastal_fishing" -> COASTAL
            "river", "river_fishing" -> RIVER
            "bazaar_bridge", "bazaar_bridge_fishing" -> BAZAAR_BRIDGE
            "pond", "inland_lake", "inland_lake_fishing", "petitinlandlakefishing" -> POND
            "six_pond", "six_ponds", "six_fishing", "petitsixpondfishing" -> SIX_POND
            "spot", "fixed", "fixed_fishing" -> SPOT
            "assist", "auto_reel" -> ASSIST
            else -> SPOT
        }
    }
}

/**
 * 计算 06:00 游戏日对应的本地日期（凌晨 00:00–05:59 归属上一游戏日）。
 */
fun serverGameDate(
    epochMs: Long,
    zoneId: ZoneId = ZoneId.systemDefault(),
): LocalDate = Instant.ofEpochMilli(epochMs)
    .atZone(zoneId)
    .minusHours(GAME_DAY_RESET_HOUR)
    .toLocalDate()

/**
 * 计算 06:00 游戏日切键（`YYYY-MM-DD`）。
 * 将时刻回退 6 小时取当地日期，使凌晨 00:00–05:59 归属上一游戏日。
 */
fun serverGameDayKey(
    epochMs: Long,
    zoneId: ZoneId = ZoneId.systemDefault(),
): String = serverGameDate(epochMs, zoneId).format(DateTimeFormatter.ISO_LOCAL_DATE)

/**
 * 计算指定游戏日键（`YYYY-MM-DD`）当日 06:00 的本地起始时间戳（毫秒）。
 * 通过 [ZoneId] 解析当地时刻，避免夏令时切换导致 23/25 小时偏移误差。
 */
fun gameDayStartEpochMs(
    dayKey: String,
    zoneId: ZoneId = ZoneId.systemDefault(),
): Long = LocalDate.parse(dayKey)
    .atTime(GAME_DAY_RESET_HOUR.toInt(), 0)
    .atZone(zoneId)
    .toInstant()
    .toEpochMilli()

/** 每分钟钓获数；钓获 <= 0 或时长不足 10 秒时返回 0.0，避免启动初期尖峰失真。 */
fun calcCatchesPerMinute(catches: Int, durationSecs: Long): Double {
    if (catches <= 0 || durationSecs < 10L) return 0.0
    return roundToDecimals(catches.toDouble() / (durationSecs.toDouble() / 60.0), decimals = 2)
}

/** 预计每小时钓获数；钓获 <= 0 或时长不足 15 秒时返回 0.0，保留 1 位小数。 */
fun calcEstimatedCatchesPerHour(catches: Int, durationSecs: Long): Double {
    if (catches <= 0 || durationSecs < 15L) return 0.0
    return roundToDecimals(catches.toDouble() / (durationSecs.toDouble() / 3600.0), decimals = 1)
}

/** 收竿成功率（%），限幅在 [0.0, 100.0] 并保留 1 位小数。 */
fun calcCatchRatePct(catches: Int, casts: Int): Double {
    if (catches <= 0 || casts <= 0) return 0.0
    val pct = (catches.toDouble() * 100.0 / casts.toDouble()).coerceIn(0.0, 100.0)
    return roundToDecimals(pct, decimals = 1)
}

/** 占比百分比（%），限幅在 [0.0, 100.0] 并保留 1 位小数。 */
fun calcSharePct(part: Int, total: Int): Double {
    if (part <= 0 || total <= 0) return 0.0
    val pct = (part.toDouble() * 100.0 / total.toDouble()).coerceIn(0.0, 100.0)
    return roundToDecimals(pct, decimals = 1)
}

private fun roundToDecimals(value: Double, decimals: Int): Double {
    if (!value.isFinite()) return 0.0
    val factor = when (decimals) {
        0 -> 1.0
        1 -> 10.0
        2 -> 100.0
        else -> 10.0.pow(decimals)
    }
    val scaled = value * factor
    if (!scaled.isFinite()) return 0.0
    val rounded = round(scaled) / factor
    return if (rounded == 0.0) 0.0 else rounded
}

@Serializable
data class FishingSessionRecord(
    val sessionId: String,
    val dayKey: String,
    val mode: String,
    val startedAtMs: Long,
    val updatedAtMs: Long,
    val endedAtMs: Long? = null,
    val durationSecs: Long = 0L,
    val status: String = STATUS_RUNNING,
    val interruptReason: String? = null,
    val casts: Int = 0,
    val catches: Int = 0,
    val goldRarityCatches: Int = 0,
    val purpleRarityCatches: Int = 0,
    val normalRarityCatches: Int = 0,
    val unknownRarityCatches: Int = 0,
    val goldShadowCatches: Int = 0,
    val radiantCatches: Int = 0,
    val newCatches: Int = 0,
    val unidentifiedCatches: Int = 0,
    val eats: Int = 0,
    val escaped: Int = 0,
    val biteTimeouts: Int = 0,
    val reelTimeouts: Int = 0,
    val timeouts: Int = 0,
    val redEvents: Int = 0,
    val fishCounts: Map<String, Int> = emptyMap(),
    val radiantFishCounts: Map<String, Int> = emptyMap(),
    val fishRarityHints: Map<String, String> = emptyMap(),
    /** 标记该切片因跨 06:00 游戏日自动切分封口，供 UI 与汇总区分正常跨日与异常中断。 */
    val rolloverSplit: Boolean = false,
    /** 跨日切分时保存原始 C++ `session_id`，便于同轮多片关联追踪与汇总去重。 */
    val parentSessionId: String? = null,
    /** #1031 本场实际生效目标品质（all / gold_priority / gold_only），缺失时不按当前配置推断。 */
    val targetQuality: String? = null,
    /** #1031 本场实际生效鱼塘巡逻策略（white_line / white_line_legacy / water_edge / inner_bank）。 */
    val patrolStrategy: String? = null,
    /** #1031 本场实际生效抛竿策略（predictive_flick / flick_cast / adaptive_flick / center_recheck 等）。 */
    val castStrategy: String? = null,
    /** #1114/#1140 单调递增场次修订号，原子落盘成功前绝不对外发布。 */
    val revision: Long = 0L,
    /** #1114 宿主单轮运行 ID（隔离并发或跨轮次场次）。 */
    val runId: String? = null,
    /** #1031 本场实际生效鱼塘分割模型（v7 / v6 / v4 / cv / v4_fallback_v7 / v6_fallback_v7）。 */
    val lineModel: String? = null,
) {
    val fishingMode: FishingMode get() = FishingMode.fromWire(mode)
    val catchesPerMinute: Double get() = calcCatchesPerMinute(catches, durationSecs)
    val estimatedCatchesPerHour: Double get() = calcEstimatedCatchesPerHour(catches, durationSecs)
    val catchRatePct: Double get() = calcCatchRatePct(catches, casts)
    val radiantSplit: RadiantNormalSplit get() = RadiantNormalSplit.of(catches, radiantCatches)
    val regularCatches: Int get() = radiantSplit.regularCount
    val radiantSharePct: Double get() = radiantSplit.radiantSharePct
    val regularSharePct: Double get() = radiantSplit.regularSharePct

    companion object {
        const val STATUS_RUNNING = "running"
        const val STATUS_COMPLETED = "completed"
        const val STATUS_STOPPED = "stopped"
        const val STATUS_INTERRUPTED = "interrupted"

        const val REASON_NO_CATCH_TIMEOUT = "no_catch_timeout"
        const val REASON_COAST_SEARCH_FAILED = "coast_search_failed"
        const val REASON_VISIT_RECOVERY_FAILED = "visit_recovery_failed"
        const val REASON_NETWORK_FATAL = "network_fatal"
        const val REASON_BAG_FULL = "bag_full"
        const val REASON_STAMINA_EMPTY = "stamina_empty"
        const val REASON_HUD_LOST = "hud_lost"

        val VALID_STATUSES: Set<String> = setOf(
            STATUS_RUNNING,
            STATUS_COMPLETED,
            STATUS_STOPPED,
            STATUS_INTERRUPTED,
        )
    }
}

@Serializable
data class FishingModeStats(
    val sessions: Int = 0,
    val casts: Int = 0,
    val catches: Int = 0,
    val goldRarityCatches: Int = 0,
    val purpleRarityCatches: Int = 0,
    val normalRarityCatches: Int = 0,
    val radiantCatches: Int = 0,
    val newCatches: Int = 0,
    val eats: Int = 0,
    val escaped: Int = 0,
    val biteTimeouts: Int = 0,
    val reelTimeouts: Int = 0,
    val timeouts: Int = 0,
    val durationSecs: Long = 0L,
    val catchesPerMinute: Double = 0.0,
    val estimatedCatchesPerHour: Double = 0.0,
    val catchRatePct: Double = 0.0,
) {
    val radiantSplit: RadiantNormalSplit get() = RadiantNormalSplit.of(catches, radiantCatches)
    val regularCatches: Int get() = radiantSplit.regularCount
    val radiantSharePct: Double get() = radiantSplit.radiantSharePct
    val regularSharePct: Double get() = radiantSplit.regularSharePct
}

@Serializable
data class SpeciesStatItem(
    val name: String,
    val rarity: FishRarity,
    val count: Int,
    val radiantCount: Int = 0,
    val sharePct: Double = 0.0,
    val lastCaughtAtMs: Long? = null,
) {
    val radiantSplit: RadiantNormalSplit get() = RadiantNormalSplit.of(count, radiantCount)
    val regularCount: Int get() = radiantSplit.regularCount
    val radiantSharePct: Double get() = radiantSplit.radiantSharePct
    val regularSharePct: Double get() = radiantSplit.regularSharePct
}

@Serializable
data class FishingDaySummary(
    val dayKey: String,
    val sessions: List<FishingSessionRecord> = emptyList(),
    val casts: Int = 0,
    val catches: Int = 0,
    val goldRarityCatches: Int = 0,
    val purpleRarityCatches: Int = 0,
    val normalRarityCatches: Int = 0,
    val unknownRarityCatches: Int = 0,
    val goldShadowCatches: Int = 0,
    val radiantCatches: Int = 0,
    val newCatches: Int = 0,
    val unidentifiedCatches: Int = 0,
    val eats: Int = 0,
    val escaped: Int = 0,
    val biteTimeouts: Int = 0,
    val reelTimeouts: Int = 0,
    val timeouts: Int = 0,
    val redEvents: Int = 0,
    val durationSecs: Long = 0L,
    val catchesPerMinute: Double = 0.0,
    val estimatedCatchesPerHour: Double = 0.0,
    val catchRatePct: Double = 0.0,
    val fishCounts: Map<String, Int> = emptyMap(),
    val radiantFishCounts: Map<String, Int> = emptyMap(),
    val speciesBreakdown: List<SpeciesStatItem> = emptyList(),
    val byMode: Map<FishingMode, FishingModeStats> = emptyMap(),
) {
    val radiantSplit: RadiantNormalSplit get() = RadiantNormalSplit.of(catches, radiantCatches)
    val regularCatches: Int get() = radiantSplit.regularCount
    val radiantSharePct: Double get() = radiantSplit.radiantSharePct
    val regularSharePct: Double get() = radiantSplit.regularSharePct
}

@Serializable
data class FishingLedgerSnapshot(
    val updatedAtMs: Long = 0L,
    val activeDays: Int = 0,
    val totalSessions: Int = 0,
    val totalCasts: Int = 0,
    val totalCatches: Int = 0,
    val goldRarityCatches: Int = 0,
    val purpleRarityCatches: Int = 0,
    val normalRarityCatches: Int = 0,
    val unknownRarityCatches: Int = 0,
    val goldShadowCatches: Int = 0,
    val radiantCatches: Int = 0,
    val newCatches: Int = 0,
    val unidentifiedCatches: Int = 0,
    val totalEats: Int = 0,
    val totalEscaped: Int = 0,
    val totalBiteTimeouts: Int = 0,
    val totalReelTimeouts: Int = 0,
    val totalTimeouts: Int = 0,
    val totalRedEvents: Int = 0,
    val totalDurationSecs: Long = 0L,
    val catchesPerMinute: Double = 0.0,
    val estimatedCatchesPerHour: Double = 0.0,
    val bestCatchesPerHour: Double = 0.0,
    val catchRatePct: Double = 0.0,
    val days: Map<String, FishingDaySummary> = emptyMap(),
    val speciesBreakdown: List<SpeciesStatItem> = emptyList(),
    val byMode: Map<FishingMode, FishingModeStats> = emptyMap(),
    val activeSessionId: String? = null,
) {
    /** 扁平化全部场次（按日期倒序），供 UI 传给 [FishingStatsAggregator.aggregateSessions] 做动态筛选。 */
    val allSessions: List<FishingSessionRecord>
        get() = days.values.flatMap { it.sessions }

    val goldSharePct: Double get() = calcSharePct(goldRarityCatches, totalCatches)
    val purpleSharePct: Double get() = calcSharePct(purpleRarityCatches, totalCatches)
    val normalSharePct: Double get() = calcSharePct(normalRarityCatches, totalCatches)
    val radiantSplit: RadiantNormalSplit get() = RadiantNormalSplit.of(totalCatches, radiantCatches)
    val regularCatches: Int get() = radiantSplit.regularCount
    val radiantSharePct: Double get() = radiantSplit.radiantSharePct
    val regularSharePct: Double get() = radiantSplit.regularSharePct

    /** 取出指定年月（如 `"2026-04"`）的全部场次。 */
    fun sessionsInMonth(yearMonth: String): List<FishingSessionRecord> =
        days.entries
            .filter { (dayKey, _) -> dayKey.startsWith(yearMonth) }
            .flatMap { (_, summary) -> summary.sessions }

    companion object {
        val EMPTY = FishingLedgerSnapshot()
    }
}

/** 磁盘落盘信封：仅持久化场次明细，聚合视图在加载时按最新鱼类目录实时重算，避免脏冗余。 */
@Serializable
data class FishingLedgerFile(
    val schemaVersion: Int = FISHING_STATS_SCHEMA_VERSION,
    val updatedAtMs: Long = 0L,
    val sessions: List<FishingSessionRecord> = emptyList(),
)

/**
 * 面向通知汇报与外部模块消费的只读渔获六项小结快照。
 *
 * 涵盖：① 用时与效率、② 场次/抛竿/上鱼/脱钩/超时/补食、③ 品质与特殊计数、
 * ④ 稀有鱼（金/紫）与全量鱼种明细、⑤ 末次状态/中断原因及跨日切分标记、⑥ 覆盖游戏日列表。
 */
@Serializable
data class FishingSummarySnapshot(
    val dayKeys: List<String> = emptyList(),
    val sessions: Int = 0,
    val durationSecs: Long = 0L,
    val casts: Int = 0,
    val catches: Int = 0,
    val escaped: Int = 0,
    val biteTimeouts: Int = 0,
    val reelTimeouts: Int = 0,
    val timeouts: Int = 0,
    val eats: Int = 0,
    val redEvents: Int = 0,
    val goldRarityCatches: Int = 0,
    val purpleRarityCatches: Int = 0,
    val normalRarityCatches: Int = 0,
    val unknownRarityCatches: Int = 0,
    val goldShadowCatches: Int = 0,
    val radiantCatches: Int = 0,
    val newCatches: Int = 0,
    val unidentifiedCatches: Int = 0,
    val catchesPerMinute: Double = 0.0,
    val estimatedCatchesPerHour: Double = 0.0,
    val catchRatePct: Double = 0.0,
    val rareSpecies: List<SpeciesStatItem> = emptyList(),
    val speciesBreakdown: List<SpeciesStatItem> = emptyList(),
    val fishCounts: Map<String, Int> = emptyMap(),
    val radiantFishCounts: Map<String, Int> = emptyMap(),
    val latestStatus: String? = null,
    val latestInterruptReason: String? = null,
    val hasRolloverSplit: Boolean = false,
) {
    val isEmpty: Boolean get() = sessions == 0 && catches == 0 && casts == 0
    val radiantSplit: RadiantNormalSplit get() = RadiantNormalSplit.of(catches, radiantCatches)
    val regularCatches: Int get() = radiantSplit.regularCount
    val radiantSharePct: Double get() = radiantSplit.radiantSharePct
    val regularSharePct: Double get() = radiantSplit.regularSharePct

    companion object {
        val EMPTY = FishingSummarySnapshot()
    }
}

/**
 * 鱼获统计聚合器：支持无筛选全局汇总，以及按「全部/本月/今日/单日/模式/鱼种」实时重算
 * 每分钟、预计每小时、金/紫/普占比与分模式对比。
 */
object FishingStatsAggregator {

    private const val STABLE_BEST_MIN_DURATION_SECS = 180L
    private const val STABLE_BEST_MIN_CATCHES = 3
    private const val MAX_FISH_NAME_LEN = 24

    fun aggregateSessions(
        sessions: List<FishingSessionRecord>,
        speciesFilter: String? = null,
        modeFilter: FishingMode? = null,
        dayKeysFilter: Set<String>? = null,
    ): FishingLedgerSnapshot {
        val canonicalSpecies = speciesFilter
            ?.trim()
            ?.takeIf(String::isNotEmpty)
            ?.let(FishRarityCatalog::canonicalDisplayName)

        val effectiveSessions = ArrayList<FishingSessionRecord>(sessions.size)
        for (raw in sessions) {
            val sanitized = sanitizeSession(raw)
            if (dayKeysFilter != null && sanitized.dayKey !in dayKeysFilter) continue
            if (modeFilter != null && FishingMode.fromWire(sanitized.mode) != modeFilter) continue
            if (canonicalSpecies != null) {
                val projected = projectForSpecies(sanitized, canonicalSpecies) ?: continue
                effectiveSessions.add(projected)
            } else {
                effectiveSessions.add(sanitized)
            }
        }

        if (effectiveSessions.isEmpty()) return FishingLedgerSnapshot.EMPTY

        val groupedByDay = effectiveSessions.groupBy { it.dayKey }
        val sortedDayKeys = groupedByDay.keys.sortedDescending()
        val daysMap = LinkedHashMap<String, FishingDaySummary>(sortedDayKeys.size)
        for (dayKey in sortedDayKeys) {
            val daySessions = groupedByDay[dayKey].orEmpty()
                .sortedWith(compareByDescending<FishingSessionRecord> { it.startedAtMs }.thenByDescending { it.updatedAtMs })
            daysMap[dayKey] = buildDaySummary(dayKey, daySessions)
        }

        var updatedAtMs = 0L
        var totalCasts = 0
        var totalCatches = 0
        var goldRarity = 0
        var purpleRarity = 0
        var normalRarity = 0
        var unknownRarity = 0
        var goldShadow = 0
        var radiant = 0
        var newCatches = 0
        var unidentified = 0
        var totalEats = 0
        var totalEscaped = 0
        var totalBiteTimeouts = 0
        var totalReelTimeouts = 0
        var totalTimeouts = 0
        var totalRedEvents = 0
        var totalDurationSecs = 0L
        var stableBestCph = 0.0
        var fallbackBestCph = 0.0
        var activeSessionId: String? = null
        var activeUpdatedAt = Long.MIN_VALUE

        val modeBuckets = LinkedHashMap<FishingMode, MutableModeBucket>()
        val speciesAcc = LinkedHashMap<String, MutableSpeciesAcc>()

        for (session in effectiveSessions) {
            if (session.updatedAtMs > updatedAtMs) updatedAtMs = session.updatedAtMs
            totalCasts += session.casts
            totalCatches += session.catches
            goldRarity += session.goldRarityCatches
            purpleRarity += session.purpleRarityCatches
            normalRarity += session.normalRarityCatches
            unknownRarity += session.unknownRarityCatches
            goldShadow += session.goldShadowCatches
            radiant += session.radiantCatches
            newCatches += session.newCatches
            unidentified += session.unidentifiedCatches
            totalEats += session.eats
            totalEscaped += session.escaped
            totalBiteTimeouts += session.biteTimeouts
            totalReelTimeouts += session.reelTimeouts
            totalTimeouts += session.timeouts
            totalRedEvents += session.redEvents
            totalDurationSecs += session.durationSecs

            val cph = calcEstimatedCatchesPerHour(session.catches, session.durationSecs)
            // 优先采用 >=180s 且 >=3 条的稳定场次计算最佳时速，与桌面端一致；
            // 尚无长场次时回退到 >=15s 的有效场次，避免新手期一直显示 0.0。
            if (session.durationSecs >= STABLE_BEST_MIN_DURATION_SECS && session.catches >= STABLE_BEST_MIN_CATCHES) {
                if (cph > stableBestCph) stableBestCph = cph
            } else if (cph > fallbackBestCph) {
                fallbackBestCph = cph
            }

            if (session.status == FishingSessionRecord.STATUS_RUNNING && session.updatedAtMs >= activeUpdatedAt) {
                activeUpdatedAt = session.updatedAtMs
                activeSessionId = session.sessionId
            }

            accumulateMode(modeBuckets, session)
            accumulateSpecies(speciesAcc, session)
        }

        val bestCph = if (stableBestCph > 0.0) stableBestCph else fallbackBestCph
        return FishingLedgerSnapshot(
            updatedAtMs = updatedAtMs,
            activeDays = daysMap.size,
            totalSessions = effectiveSessions.size,
            totalCasts = totalCasts,
            totalCatches = totalCatches,
            goldRarityCatches = goldRarity,
            purpleRarityCatches = purpleRarity,
            normalRarityCatches = normalRarity,
            unknownRarityCatches = unknownRarity,
            goldShadowCatches = goldShadow,
            radiantCatches = radiant,
            newCatches = newCatches,
            unidentifiedCatches = unidentified,
            totalEats = totalEats,
            totalEscaped = totalEscaped,
            totalBiteTimeouts = totalBiteTimeouts,
            totalReelTimeouts = totalReelTimeouts,
            totalTimeouts = totalTimeouts,
            totalRedEvents = totalRedEvents,
            totalDurationSecs = totalDurationSecs,
            catchesPerMinute = calcCatchesPerMinute(totalCatches, totalDurationSecs),
            estimatedCatchesPerHour = calcEstimatedCatchesPerHour(totalCatches, totalDurationSecs),
            bestCatchesPerHour = bestCph,
            catchRatePct = calcCatchRatePct(totalCatches, totalCasts),
            days = daysMap,
            speciesBreakdown = buildSpeciesBreakdown(speciesAcc, totalCatches),
            byMode = finalizeModeMap(modeBuckets),
            activeSessionId = activeSessionId,
        )
    }

    /**
     * 规范化并自洽单场记录：合并 OCR 别名鱼名、按最新目录校准已知鱼种品质，
     * 并保持不变量 `gold + purple + normal + unknown == catches`。
     */
    internal fun sanitizeSession(session: FishingSessionRecord): FishingSessionRecord {
        val cleanFish = sanitizeCountMap(session.fishCounts)
        val cleanRadiantFish = sanitizeCountMap(session.radiantFishCounts)
        val cleanHints = sanitizeHintsMap(session.fishRarityHints)

        var namedGold = 0
        var namedPurple = 0
        var namedNormal = 0
        var namedUnknown = 0
        var namedTotal = 0

        for ((name, qty) in cleanFish) {
            namedTotal += qty
            when (FishRarityCatalog.resolveRarity(name, cleanHints[name])) {
                FishRarity.GOLD -> namedGold += qty
                FishRarity.PURPLE -> namedPurple += qty
                FishRarity.NORMAL -> namedNormal += qty
                FishRarity.UNKNOWN -> namedUnknown += qty
            }
        }

        val safeCatches = maxOf(session.catches.coerceAtLeast(0), namedTotal)
        val unid = (safeCatches - namedTotal).coerceAtLeast(0)

        // 未识别鱼获若携带 toast_rarity，其品质计数只允许消耗 unid 预算，不覆盖已知鱼种固有品质
        val extraGold = (session.goldRarityCatches.coerceAtLeast(0) - namedGold).coerceAtLeast(0).coerceAtMost(unid)
        val remAfterGold = unid - extraGold
        val extraPurple = (session.purpleRarityCatches.coerceAtLeast(0) - namedPurple).coerceAtLeast(0).coerceAtMost(remAfterGold)
        val remAfterPurple = remAfterGold - extraPurple
        val extraNormal = (session.normalRarityCatches.coerceAtLeast(0) - namedNormal).coerceAtLeast(0).coerceAtMost(remAfterPurple)
        val remUnknown = remAfterPurple - extraNormal

        val gold = namedGold + extraGold
        val purple = namedPurple + extraPurple
        val normal = namedNormal + extraNormal
        val unknown = namedUnknown + remUnknown

        val namedRadiantTotal = cleanRadiantFish.values.sum()
        val safeRadiant = maxOf(namedRadiantTotal, session.radiantCatches.coerceAtLeast(0))
            .coerceAtMost(maxOf(safeCatches, namedRadiantTotal))

        val safeStatus = session.status.trim().lowercase().let {
            if (it in FishingSessionRecord.VALID_STATUSES) it else FishingSessionRecord.STATUS_COMPLETED
        }
        val safeInterruptReason = session.interruptReason
            ?.trim()
            ?.takeIf(String::isNotEmpty)
            ?.takeIf { safeStatus == FishingSessionRecord.STATUS_INTERRUPTED }

        val safeBiteTimeouts = session.biteTimeouts.coerceAtLeast(0)
        val safeReelTimeouts = session.reelTimeouts.coerceAtLeast(0)
        val safeTimeouts = maxOf(session.timeouts.coerceAtLeast(0), safeBiteTimeouts + safeReelTimeouts)

        return session.copy(
            mode = FishingMode.fromWire(session.mode).wire,
            durationSecs = session.durationSecs.coerceAtLeast(0L),
            status = safeStatus,
            interruptReason = safeInterruptReason,
            casts = session.casts.coerceAtLeast(0),
            catches = safeCatches,
            goldRarityCatches = gold,
            purpleRarityCatches = purple,
            normalRarityCatches = normal,
            unknownRarityCatches = unknown,
            goldShadowCatches = session.goldShadowCatches.coerceAtLeast(0),
            radiantCatches = safeRadiant,
            newCatches = session.newCatches.coerceAtLeast(0),
            unidentifiedCatches = unid,
            eats = session.eats.coerceAtLeast(0),
            escaped = session.escaped.coerceAtLeast(0),
            biteTimeouts = safeBiteTimeouts,
            reelTimeouts = safeReelTimeouts,
            timeouts = safeTimeouts,
            redEvents = session.redEvents.coerceAtLeast(0),
            fishCounts = cleanFish,
            radiantFishCounts = cleanRadiantFish,
            fishRarityHints = cleanHints,
            parentSessionId = session.parentSessionId?.trim()?.takeIf(String::isNotEmpty),
        )
    }

    /** 将给定场次集合汇总为只读六项小结，供通知推送与跨模块查询复用。 */
    fun summarizeSessions(sessions: List<FishingSessionRecord>): FishingSummarySnapshot {
        if (sessions.isEmpty()) return FishingSummarySnapshot.EMPTY
        val sanitized = sessions.map(::sanitizeSession)
        val snap = aggregateSessions(sanitized)
        if (snap.totalSessions == 0) return FishingSummarySnapshot.EMPTY

        val fishCounts = LinkedHashMap<String, Int>()
        val radiantFishCounts = LinkedHashMap<String, Int>()
        var hasRolloverSplit = false
        for (rec in sanitized) {
            if (rec.rolloverSplit) hasRolloverSplit = true
            for ((name, qty) in rec.fishCounts) {
                fishCounts[name] = (fishCounts[name] ?: 0) + qty
            }
            for ((name, qty) in rec.radiantFishCounts) {
                radiantFishCounts[name] = (radiantFishCounts[name] ?: 0) + qty
            }
        }

        val latest = sanitized.maxWithOrNull(
            compareBy<FishingSessionRecord> { it.endedAtMs ?: it.updatedAtMs }
                .thenBy { it.startedAtMs },
        )
        val rareSpecies = snap.speciesBreakdown
            .filter { it.rarity == FishRarity.GOLD || it.rarity == FishRarity.PURPLE }
            .sortedWith(
                compareBy<SpeciesStatItem> { it.rarity.sortRank }
                    .thenByDescending { it.count }
                    .thenByDescending { it.radiantCount }
                    .thenBy { it.name },
            )

        return FishingSummarySnapshot(
            dayKeys = snap.days.keys.toList(),
            sessions = snap.totalSessions,
            durationSecs = snap.totalDurationSecs,
            casts = snap.totalCasts,
            catches = snap.totalCatches,
            escaped = snap.totalEscaped,
            biteTimeouts = snap.totalBiteTimeouts,
            reelTimeouts = snap.totalReelTimeouts,
            timeouts = snap.totalTimeouts,
            eats = snap.totalEats,
            redEvents = snap.totalRedEvents,
            goldRarityCatches = snap.goldRarityCatches,
            purpleRarityCatches = snap.purpleRarityCatches,
            normalRarityCatches = snap.normalRarityCatches,
            unknownRarityCatches = snap.unknownRarityCatches,
            goldShadowCatches = snap.goldShadowCatches,
            radiantCatches = snap.radiantCatches,
            newCatches = snap.newCatches,
            unidentifiedCatches = snap.unidentifiedCatches,
            catchesPerMinute = snap.catchesPerMinute,
            estimatedCatchesPerHour = snap.estimatedCatchesPerHour,
            catchRatePct = snap.catchRatePct,
            rareSpecies = rareSpecies,
            speciesBreakdown = snap.speciesBreakdown,
            fishCounts = fishCounts,
            radiantFishCounts = radiantFishCounts,
            latestStatus = latest?.status,
            latestInterruptReason = latest?.interruptReason,
            hasRolloverSplit = hasRolloverSplit,
        )
    }

    /**
     * 按时间窗筛选与单轮任务相交的钓鱼会话列表，并按 `parentSessionId` 合并跨 06:00 游戏日切片，
     * 供只读统计与匿名遥测汇总复用。
     */
    fun sessionsInWindow(
        sessions: List<FishingSessionRecord>,
        windowStartMs: Long,
        windowEndMs: Long = Long.MAX_VALUE,
        toleranceMs: Long = 2_000L,
    ): List<FishingSessionRecord> {
        if (sessions.isEmpty()) return emptyList()
        val safeTol = toleranceMs.coerceAtLeast(0L)
        val effectiveStart = (windowStartMs - safeTol).coerceAtLeast(0L)
        val effectiveEnd = if (windowEndMs >= Long.MAX_VALUE - safeTol) {
            Long.MAX_VALUE
        } else {
            (windowEndMs + safeTol).coerceAtLeast(effectiveStart)
        }
        val matched = sessions.asSequence()
            .filter { rec ->
                val recEnd = rec.endedAtMs ?: rec.updatedAtMs
                recEnd >= effectiveStart && rec.startedAtMs <= effectiveEnd
            }
            .map(::sanitizeSession)
            .toList()
        if (matched.isEmpty()) return emptyList()

        val grouped = LinkedHashMap<String, MutableList<FishingSessionRecord>>()
        for (rec in matched) {
            val rootKey = rec.parentSessionId?.takeIf(String::isNotBlank) ?: rec.sessionId
            grouped.getOrPut(rootKey) { mutableListOf() }.add(rec)
        }
        return grouped.entries.map { (rootKey, rawSlices) ->
            val slices = rawSlices.sortedWith(
                compareBy<FishingSessionRecord> { it.startedAtMs }.thenBy { it.updatedAtMs },
            )
            if (slices.size == 1) {
                slices.first()
            } else {
                val first = slices.first()
                val last = slices.last()
                val mergedFish = LinkedHashMap<String, Int>()
                val mergedRadiant = LinkedHashMap<String, Int>()
                val mergedHints = LinkedHashMap<String, String>()
                for (slice in slices) {
                    slice.fishCounts.forEach { (k, v) -> mergedFish[k] = (mergedFish[k] ?: 0) + v }
                    slice.radiantFishCounts.forEach { (k, v) -> mergedRadiant[k] = (mergedRadiant[k] ?: 0) + v }
                    slice.fishRarityHints.forEach { (k, v) -> mergedHints.putIfAbsent(k, v) }
                }
                FishingSessionRecord(
                    sessionId = rootKey,
                    dayKey = last.dayKey,
                    mode = last.mode.ifBlank { first.mode },
                    startedAtMs = first.startedAtMs,
                    updatedAtMs = slices.maxOf { it.updatedAtMs },
                    endedAtMs = last.endedAtMs,
                    durationSecs = slices.sumOf { it.durationSecs },
                    status = last.status,
                    interruptReason = last.interruptReason
                        ?: slices.lastOrNull { !it.interruptReason.isNullOrBlank() }?.interruptReason,
                    casts = slices.sumOf { it.casts },
                    catches = slices.sumOf { it.catches },
                    goldRarityCatches = slices.sumOf { it.goldRarityCatches },
                    purpleRarityCatches = slices.sumOf { it.purpleRarityCatches },
                    normalRarityCatches = slices.sumOf { it.normalRarityCatches },
                    unknownRarityCatches = slices.sumOf { it.unknownRarityCatches },
                    goldShadowCatches = slices.sumOf { it.goldShadowCatches },
                    radiantCatches = slices.sumOf { it.radiantCatches },
                    newCatches = slices.sumOf { it.newCatches },
                    unidentifiedCatches = slices.sumOf { it.unidentifiedCatches },
                    eats = slices.sumOf { it.eats },
                    escaped = slices.sumOf { it.escaped },
                    biteTimeouts = slices.sumOf { it.biteTimeouts },
                    reelTimeouts = slices.sumOf { it.reelTimeouts },
                    timeouts = slices.sumOf { it.timeouts },
                    redEvents = slices.sumOf { it.redEvents },
                    fishCounts = mergedFish,
                    radiantFishCounts = mergedRadiant,
                    fishRarityHints = mergedHints,
                    rolloverSplit = slices.any { it.rolloverSplit },
                    parentSessionId = null,
                    targetQuality = last.targetQuality
                        ?: slices.lastOrNull { !it.targetQuality.isNullOrBlank() }?.targetQuality,
                    patrolStrategy = last.patrolStrategy
                        ?: slices.lastOrNull { !it.patrolStrategy.isNullOrBlank() }?.patrolStrategy,
                    castStrategy = last.castStrategy
                        ?: slices.lastOrNull { !it.castStrategy.isNullOrBlank() }?.castStrategy,
                    lineModel = last.lineModel
                        ?: slices.lastOrNull { !it.lineModel.isNullOrBlank() }?.lineModel,
                )
            }
        }.sortedWith(compareBy<FishingSessionRecord> { it.startedAtMs }.thenBy { it.updatedAtMs })
    }

    /** 按时间窗筛选与单轮运行相交的场次并汇总六项小结；允许 [toleranceMs] 对齐时钟边界。 */
    fun summarizeWindow(
        sessions: List<FishingSessionRecord>,
        windowStartMs: Long,
        windowEndMs: Long = Long.MAX_VALUE,
        toleranceMs: Long = 2_000L,
    ): FishingSummarySnapshot {
        if (sessions.isEmpty()) return FishingSummarySnapshot.EMPTY
        val effectiveStart = (windowStartMs - toleranceMs.coerceAtLeast(0L)).coerceAtLeast(0L)
        val effectiveEnd = windowEndMs.coerceAtLeast(effectiveStart)
        val matched = sessions.filter { rec ->
            val recEnd = rec.endedAtMs ?: rec.updatedAtMs
            recEnd >= effectiveStart && rec.startedAtMs <= effectiveEnd
        }
        return summarizeSessions(matched)
    }

    /**
     * G-19 按「全部 / 仅焕彩 / 仅普通（非焕彩）」维度投影并聚合钓鱼场次。
     *
     * 严格向后兼容旧记录：缺少 `radiantCatches`/`radiantFishCounts` 时默认 0 焕彩（全部归普通）。
     */
    fun aggregateByRadiantFilter(
        sessions: List<FishingSessionRecord>,
        radiantFilter: RadiantSplitFilter,
        speciesFilter: String? = null,
        modeFilter: FishingMode? = null,
        dayKeysFilter: Set<String>? = null,
    ): FishingLedgerSnapshot {
        if (radiantFilter == RadiantSplitFilter.ALL) {
            return aggregateSessions(
                sessions = sessions,
                speciesFilter = speciesFilter,
                modeFilter = modeFilter,
                dayKeysFilter = dayKeysFilter,
            )
        }
        val projected = sessions.mapNotNull { raw ->
            projectForRadiantFilter(sanitizeSession(raw), radiantFilter)
        }
        return aggregateSessions(
            sessions = projected,
            speciesFilter = speciesFilter,
            modeFilter = modeFilter,
            dayKeysFilter = dayKeysFilter,
        )
    }

    private fun projectForRadiantFilter(
        session: FishingSessionRecord,
        filter: RadiantSplitFilter,
    ): FishingSessionRecord? {
        val safeTotal = session.catches.coerceAtLeast(0)
        val safeRadiant = session.radiantCatches.coerceIn(0, safeTotal)
        val regularTotal = (safeTotal - safeRadiant).coerceAtLeast(0)

        return when (filter) {
            RadiantSplitFilter.ALL -> session
            RadiantSplitFilter.RADIANT_ONLY -> {
                if (safeRadiant <= 0) return null
                val radFish = LinkedHashMap<String, Int>()
                for ((name, rQty) in session.radiantFishCounts) {
                    val clamped = rQty.coerceIn(0, session.fishCounts[name] ?: rQty)
                    if (clamped > 0) radFish[name] = clamped
                }
                val namedRad = radFish.values.sum()
                val effTotal = maxOf(safeRadiant, namedRad)
                session.copy(
                    catches = effTotal,
                    radiantCatches = effTotal,
                    goldRarityCatches = 0,
                    purpleRarityCatches = 0,
                    normalRarityCatches = 0,
                    unknownRarityCatches = 0,
                    unidentifiedCatches = (effTotal - namedRad).coerceAtLeast(0),
                    fishCounts = radFish,
                    radiantFishCounts = radFish,
                )
            }
            RadiantSplitFilter.REGULAR_ONLY -> {
                if (regularTotal <= 0) return null
                val regFish = LinkedHashMap<String, Int>()
                for ((name, totalQty) in session.fishCounts) {
                    val radQty = (session.radiantFishCounts[name] ?: 0).coerceIn(0, totalQty)
                    val rem = (totalQty - radQty).coerceAtLeast(0)
                    if (rem > 0) regFish[name] = rem
                }
                val namedReg = regFish.values.sum()
                val effTotal = maxOf(regularTotal, namedReg)
                session.copy(
                    catches = effTotal,
                    radiantCatches = 0,
                    goldRarityCatches = 0,
                    purpleRarityCatches = 0,
                    normalRarityCatches = 0,
                    unknownRarityCatches = 0,
                    unidentifiedCatches = (effTotal - namedReg).coerceAtLeast(0),
                    fishCounts = regFish,
                    radiantFishCounts = emptyMap(),
                )
            }
        }
    }

    /** 按单鱼种投影场次：保留时长与抛竿投入，将钓获与品质聚焦到目标鱼种以便重算单鱼效率。 */
    private fun projectForSpecies(
        session: FishingSessionRecord,
        canonicalSpecies: String,
    ): FishingSessionRecord? {
        val qty = session.fishCounts[canonicalSpecies] ?: 0
        val radiantQty = (session.radiantFishCounts[canonicalSpecies] ?: 0).coerceAtMost(maxOf(qty, 0))
        if (qty <= 0 && radiantQty <= 0) return null
        val effectiveQty = maxOf(qty, radiantQty)
        val rarity = FishRarityCatalog.resolveRarity(canonicalSpecies, session.fishRarityHints[canonicalSpecies])
        val hints = session.fishRarityHints[canonicalSpecies]?.let { mapOf(canonicalSpecies to it) } ?: emptyMap()
        return session.copy(
            catches = effectiveQty,
            goldRarityCatches = if (rarity == FishRarity.GOLD) effectiveQty else 0,
            purpleRarityCatches = if (rarity == FishRarity.PURPLE) effectiveQty else 0,
            normalRarityCatches = if (rarity == FishRarity.NORMAL) effectiveQty else 0,
            unknownRarityCatches = if (rarity == FishRarity.UNKNOWN) effectiveQty else 0,
            goldShadowCatches = session.goldShadowCatches.coerceAtMost(effectiveQty),
            radiantCatches = radiantQty,
            newCatches = session.newCatches.coerceAtMost(effectiveQty),
            unidentifiedCatches = 0,
            fishCounts = mapOf(canonicalSpecies to effectiveQty),
            radiantFishCounts = if (radiantQty > 0) mapOf(canonicalSpecies to radiantQty) else emptyMap(),
            fishRarityHints = hints,
        )
    }

    private fun buildDaySummary(
        dayKey: String,
        sessions: List<FishingSessionRecord>,
    ): FishingDaySummary {
        var casts = 0
        var catches = 0
        var gold = 0
        var purple = 0
        var normal = 0
        var unknown = 0
        var goldShadow = 0
        var radiant = 0
        var newCatches = 0
        var unid = 0
        var eats = 0
        var escaped = 0
        var biteTimeouts = 0
        var reelTimeouts = 0
        var timeouts = 0
        var redEvents = 0
        var durationSecs = 0L

        val fishCounts = LinkedHashMap<String, Int>()
        val radiantCounts = LinkedHashMap<String, Int>()
        val modeBuckets = LinkedHashMap<FishingMode, MutableModeBucket>()
        val speciesAcc = LinkedHashMap<String, MutableSpeciesAcc>()

        for (session in sessions) {
            casts += session.casts
            catches += session.catches
            gold += session.goldRarityCatches
            purple += session.purpleRarityCatches
            normal += session.normalRarityCatches
            unknown += session.unknownRarityCatches
            goldShadow += session.goldShadowCatches
            radiant += session.radiantCatches
            newCatches += session.newCatches
            unid += session.unidentifiedCatches
            eats += session.eats
            escaped += session.escaped
            biteTimeouts += session.biteTimeouts
            reelTimeouts += session.reelTimeouts
            timeouts += session.timeouts
            redEvents += session.redEvents
            durationSecs += session.durationSecs

            for ((name, qty) in session.fishCounts) {
                fishCounts[name] = (fishCounts[name] ?: 0) + qty
            }
            for ((name, qty) in session.radiantFishCounts) {
                radiantCounts[name] = (radiantCounts[name] ?: 0) + qty
            }
            accumulateMode(modeBuckets, session)
            accumulateSpecies(speciesAcc, session)
        }

        return FishingDaySummary(
            dayKey = dayKey,
            sessions = sessions,
            casts = casts,
            catches = catches,
            goldRarityCatches = gold,
            purpleRarityCatches = purple,
            normalRarityCatches = normal,
            unknownRarityCatches = unknown,
            goldShadowCatches = goldShadow,
            radiantCatches = radiant,
            newCatches = newCatches,
            unidentifiedCatches = unid,
            eats = eats,
            escaped = escaped,
            biteTimeouts = biteTimeouts,
            reelTimeouts = reelTimeouts,
            timeouts = timeouts,
            redEvents = redEvents,
            durationSecs = durationSecs,
            catchesPerMinute = calcCatchesPerMinute(catches, durationSecs),
            estimatedCatchesPerHour = calcEstimatedCatchesPerHour(catches, durationSecs),
            catchRatePct = calcCatchRatePct(catches, casts),
            fishCounts = fishCounts,
            radiantFishCounts = radiantCounts,
            speciesBreakdown = buildSpeciesBreakdown(speciesAcc, catches),
            byMode = finalizeModeMap(modeBuckets),
        )
    }

    private fun accumulateMode(
        buckets: MutableMap<FishingMode, MutableModeBucket>,
        session: FishingSessionRecord,
    ) {
        val mode = FishingMode.fromWire(session.mode)
        val bucket = buckets.getOrPut(mode) { MutableModeBucket() }
        bucket.sessions += 1
        bucket.casts += session.casts
        bucket.catches += session.catches
        bucket.goldRarityCatches += session.goldRarityCatches
        bucket.purpleRarityCatches += session.purpleRarityCatches
        bucket.normalRarityCatches += session.normalRarityCatches
        bucket.radiantCatches += session.radiantCatches
        bucket.newCatches += session.newCatches
        bucket.eats += session.eats
        bucket.escaped += session.escaped
        bucket.biteTimeouts += session.biteTimeouts
        bucket.reelTimeouts += session.reelTimeouts
        bucket.timeouts += session.timeouts
        bucket.durationSecs += session.durationSecs
    }

    private fun finalizeModeMap(
        buckets: Map<FishingMode, MutableModeBucket>,
    ): Map<FishingMode, FishingModeStats> {
        val ordered = LinkedHashMap<FishingMode, FishingModeStats>(buckets.size)
        for (mode in FishingMode.entries) {
            val b = buckets[mode] ?: continue
            ordered[mode] = FishingModeStats(
                sessions = b.sessions,
                casts = b.casts,
                catches = b.catches,
                goldRarityCatches = b.goldRarityCatches,
                purpleRarityCatches = b.purpleRarityCatches,
                normalRarityCatches = b.normalRarityCatches,
                radiantCatches = b.radiantCatches,
                newCatches = b.newCatches,
                eats = b.eats,
                escaped = b.escaped,
                biteTimeouts = b.biteTimeouts,
                reelTimeouts = b.reelTimeouts,
                timeouts = b.timeouts,
                durationSecs = b.durationSecs,
                catchesPerMinute = calcCatchesPerMinute(b.catches, b.durationSecs),
                estimatedCatchesPerHour = calcEstimatedCatchesPerHour(b.catches, b.durationSecs),
                catchRatePct = calcCatchRatePct(b.catches, b.casts),
            )
        }
        return ordered
    }

    private fun accumulateSpecies(
        speciesMap: MutableMap<String, MutableSpeciesAcc>,
        session: FishingSessionRecord,
    ) {
        val stamp = (session.endedAtMs ?: session.updatedAtMs).takeIf { it > 0L }
        for ((name, qty) in session.fishCounts) {
            if (qty <= 0) continue
            val resolved = FishRarityCatalog.resolveRarity(name, session.fishRarityHints[name])
            val acc = speciesMap.getOrPut(name) { MutableSpeciesAcc(rarity = resolved) }
            acc.count += qty
            if (resolved.sortRank < acc.rarity.sortRank) {
                acc.rarity = resolved
            }
            if (stamp != null && (acc.lastCaughtAtMs == null || stamp > acc.lastCaughtAtMs!!)) {
                acc.lastCaughtAtMs = stamp
            }
        }
        for ((name, rqty) in session.radiantFishCounts) {
            if (rqty <= 0) continue
            val resolved = FishRarityCatalog.resolveRarity(name, session.fishRarityHints[name])
            val acc = speciesMap.getOrPut(name) { MutableSpeciesAcc(rarity = resolved) }
            acc.radiantCount += rqty
            if (resolved.sortRank < acc.rarity.sortRank) {
                acc.rarity = resolved
            }
            if (stamp != null && (acc.lastCaughtAtMs == null || stamp > acc.lastCaughtAtMs!!)) {
                acc.lastCaughtAtMs = stamp
            }
        }
    }

    private fun buildSpeciesBreakdown(
        speciesMap: Map<String, MutableSpeciesAcc>,
        totalCatches: Int,
    ): List<SpeciesStatItem> = speciesMap.entries
        .map { (name, acc) ->
            SpeciesStatItem(
                name = name,
                rarity = acc.rarity,
                count = acc.count,
                radiantCount = acc.radiantCount,
                sharePct = calcSharePct(acc.count, totalCatches),
                lastCaughtAtMs = acc.lastCaughtAtMs,
            )
        }
        .sortedWith(
            compareByDescending<SpeciesStatItem> { it.count }
                .thenBy { it.rarity.sortRank }
                .thenByDescending { it.radiantCount }
                .thenBy { it.name },
        )

    private fun sanitizeCountMap(raw: Map<String, Int>): Map<String, Int> {
        if (raw.isEmpty()) return emptyMap()
        val out = LinkedHashMap<String, Int>(raw.size)
        for ((k, v) in raw) {
            if (v <= 0) continue
            val name = FishRarityCatalog.canonicalDisplayName(k)
            if (name.isEmpty() || name.length > MAX_FISH_NAME_LEN) continue
            out[name] = (out[name] ?: 0) + v
        }
        return out
    }

    private fun sanitizeHintsMap(raw: Map<String, String>): Map<String, String> {
        if (raw.isEmpty()) return emptyMap()
        val out = LinkedHashMap<String, String>(raw.size)
        for ((k, v) in raw) {
            val name = FishRarityCatalog.canonicalDisplayName(k)
            if (name.isEmpty() || name.length > MAX_FISH_NAME_LEN) continue
            val resolved = FishRarityCatalog.resolveRarity(name, v)
            if (resolved == FishRarity.UNKNOWN) continue
            val existing = out[name]?.let(FishRarity::fromWire)
            if (existing == null || resolved.sortRank < existing.sortRank) {
                out[name] = resolved.wire
            }
        }
        return out
    }

    private class MutableModeBucket {
        var sessions: Int = 0
        var casts: Int = 0
        var catches: Int = 0
        var goldRarityCatches: Int = 0
        var purpleRarityCatches: Int = 0
        var normalRarityCatches: Int = 0
        var radiantCatches: Int = 0
        var newCatches: Int = 0
        var eats: Int = 0
        var escaped: Int = 0
        var biteTimeouts: Int = 0
        var reelTimeouts: Int = 0
        var timeouts: Int = 0
        var durationSecs: Long = 0L
    }

    private class MutableSpeciesAcc(
        var rarity: FishRarity,
        var count: Int = 0,
        var radiantCount: Int = 0,
        var lastCaughtAtMs: Long? = null,
    )
}
