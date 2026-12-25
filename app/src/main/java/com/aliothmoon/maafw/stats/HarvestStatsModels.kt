package com.aliothmoon.maafw.stats

import io.github.huanxin886.petitmeow.core.json.AppJson
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json

const val HARVEST_STATS_SCHEMA_VERSION = 1

val HarvestStatsJson: Json = AppJson.DefaultEncoded

/** 单条未识别拾取记录（保留 OCR 原文供后续补词）。 */
@Serializable
data class UnrecognizedHarvestEntry(
    val rawText: String,
    val count: Int = 1,
    val lastSeenAtMs: Long = 0L,
    val kindHint: String = "",
)

/** #1140 账本原子落盘成功后发出的版本化提交通知（零 PII、零 OCR 原文，仅含场次修订号与累计计数）。 */
data class HarvestSessionCommitEvent(
    val runId: String?,
    val dayKey: String,
    val sessionId: String,
    val revision: Long,
    val scene: String,   // "fish" | "shore" | "insect"
    val reason: String,  // "catch" | "upgrade" | "finish" | "rollover" | "reset"
    val status: String,  // "running" | "completed" | "stopped" | "interrupted"
    val catches: Int,
    val occurredAtMs: Long,
)

/** 焕彩 / 普通（非焕彩）维度拆分聚合值对象；旧统计记录缺少焕彩字段时自动 100% 归普通。 */
data class RadiantNormalSplit(
    val totalCount: Int = 0,
    val radiantCount: Int = 0,
    val regularCount: Int = 0,
    val radiantSharePct: Double = 0.0,
    val regularSharePct: Double = 0.0,
) {
    companion object {
        val EMPTY = RadiantNormalSplit()

        fun of(totalCount: Int, radiantCount: Int): RadiantNormalSplit {
            val safeTotal = totalCount.coerceAtLeast(0)
            val safeRadiant = radiantCount.coerceIn(0, safeTotal)
            val regular = (safeTotal - safeRadiant).coerceAtLeast(0)
            return RadiantNormalSplit(
                totalCount = safeTotal,
                radiantCount = safeRadiant,
                regularCount = regular,
                radiantSharePct = calcSharePct(safeRadiant, safeTotal),
                regularSharePct = calcSharePct(regular, safeTotal),
            )
        }
    }
}

/** 收获统计「焕彩 / 普通」筛选维度。 */
enum class RadiantSplitFilter {
    ALL,
    RADIANT_ONLY,
    REGULAR_ONLY,
}

/** 单物种焕彩 / 普通维度拆分项。 */
data class HarvestSpeciesSplitItem(
    val name: String,
    val totalCount: Int,
    val radiantCount: Int,
    val regularCount: Int,
    val radiantSharePct: Double,
)

/** 单小时桶（0..23）焕彩 / 普通拆分项。 */
data class HarvestHourlySplitBucket(
    val hour: Int,
    val totalCount: Int,
    val radiantCount: Int,
    val regularCount: Int,
)

/** 单场常驻收获记录（按 06:00 游戏日切分，支持钓鱼 / 赶海 / 捕虫）。 */
@Serializable
data class HarvestSessionRecord(
    val sessionId: String,
    val dayKey: String,
    val kind: String, // "fish" | "shore" | "insect"
    val startedAtMs: Long,
    val updatedAtMs: Long,
    val endedAtMs: Long? = null,
    val status: String = FishingSessionRecord.STATUS_RUNNING,
    val revision: Long = 0L,
    val runId: String? = null,
    val parentSessionId: String? = null,
    val rolloverSplit: Boolean = false,
    val totalCount: Int = 0,
    val goldCount: Int = 0,
    val purpleCount: Int = 0,
    val normalCount: Int = 0,
    val radiantCount: Int = 0,
    val newCount: Int = 0,
    val speciesCounts: Map<String, Int> = emptyMap(),
    val radiantSpeciesCounts: Map<String, Int> = emptyMap(),
    val hourlyCounts: List<Int> = List(24) { 0 },
    /** G-19 向后兼容可选字段：旧记录缺省为空列表，代表历史各小时收获全部归普通（非焕彩）。 */
    val radiantHourlyCounts: List<Int> = emptyList(),
) {
    val harvestKind: HarvestKind get() = HarvestKind.fromWire(kind) ?: HarvestKind.SHORE
    val regularCount: Int get() = (totalCount.coerceAtLeast(0) - radiantCount.coerceIn(0, totalCount.coerceAtLeast(0))).coerceAtLeast(0)
    val radiantSplit: RadiantNormalSplit get() = RadiantNormalSplit.of(totalCount, radiantCount)
}

@Serializable
data class HarvestLedgerFile(
    val schemaVersion: Int = HARVEST_STATS_SCHEMA_VERSION,
    val updatedAtMs: Long = 0L,
    val lastAcceptedAtUs: Long = 0L,
    val sessions: List<HarvestSessionRecord> = emptyList(),
    val unrecognized: List<UnrecognizedHarvestEntry> = emptyList(),
)

/** 某一分类（鱼类 / 赶海 / 捕虫）的聚合报告快照。 */
data class HarvestKindSummary(
    val kind: HarvestKind,
    val totalCount: Int = 0,
    val goldCount: Int = 0,
    val purpleCount: Int = 0,
    val normalCount: Int = 0,
    val radiantCount: Int = 0,
    val newCount: Int = 0,
    val sessionCount: Int = 0,
    val speciesCounts: Map<String, Int> = emptyMap(),
    val radiantSpeciesCounts: Map<String, Int> = emptyMap(),
    val hourlyCounts: List<Int> = List(24) { 0 },
    val estimatedCoins: Long = 0L,
    val radiantHourlyCounts: List<Int> = List(24) { 0 },
) {
    val radiantSplit: RadiantNormalSplit
        get() = RadiantNormalSplit.of(totalCount = totalCount, radiantCount = radiantCount)

    /** 非焕彩普通收获数（区别于稀有度维度的 [normalCount]）。 */
    val regularCount: Int get() = radiantSplit.regularCount
    val radiantSharePct: Double get() = radiantSplit.radiantSharePct
    val regularSharePct: Double get() = radiantSplit.regularSharePct

    /** 按总收获降序排列的物种焕彩 / 普通明细；旧数据缺少焕彩计数时默认归普通。 */
    val speciesSplits: List<HarvestSpeciesSplitItem>
        get() = speciesCounts.entries
            .map { (name, rawTotal) ->
                val total = rawTotal.coerceAtLeast(0)
                val rad = (radiantSpeciesCounts[name] ?: 0).coerceIn(0, total)
                val reg = (total - rad).coerceAtLeast(0)
                HarvestSpeciesSplitItem(
                    name = name,
                    totalCount = total,
                    radiantCount = rad,
                    regularCount = reg,
                    radiantSharePct = calcSharePct(rad, total),
                )
            }
            .sortedWith(
                compareByDescending<HarvestSpeciesSplitItem> { it.totalCount }
                    .thenByDescending { it.radiantCount }
                    .thenBy { it.name },
            )

    /** 24 小时分桶的焕彩 / 普通拆分明细，严格满足 `radiantCount <= totalCount`。 */
    val hourlySplits: List<HarvestHourlySplitBucket>
        get() = (0 until 24).map { hour ->
            val total = (hourlyCounts.getOrNull(hour) ?: 0).coerceAtLeast(0)
            val rad = (radiantHourlyCounts.getOrNull(hour) ?: 0).coerceIn(0, total)
            HarvestHourlySplitBucket(
                hour = hour,
                totalCount = total,
                radiantCount = rad,
                regularCount = (total - rad).coerceAtLeast(0),
            )
        }

    fun filteredSpeciesSplits(filter: RadiantSplitFilter): List<HarvestSpeciesSplitItem> = when (filter) {
        RadiantSplitFilter.ALL -> speciesSplits
        RadiantSplitFilter.RADIANT_ONLY -> speciesSplits
            .filter { it.radiantCount > 0 }
            .sortedWith(compareByDescending<HarvestSpeciesSplitItem> { it.radiantCount }.thenBy { it.name })
        RadiantSplitFilter.REGULAR_ONLY -> speciesSplits
            .filter { it.regularCount > 0 }
            .sortedWith(compareByDescending<HarvestSpeciesSplitItem> { it.regularCount }.thenBy { it.name })
    }

    val bestHour: Int?
        get() {
            var bestIdx = -1
            var bestVal = 0
            for (h in 0 until minOf(24, hourlyCounts.size)) {
                if (hourlyCounts[h] > bestVal) {
                    bestVal = hourlyCounts[h]
                    bestIdx = h
                }
            }
            return if (bestIdx >= 0) bestIdx else null
        }
}

data class HarvestLedgerSnapshot(
    val updatedAtMs: Long = 0L,
    val sessions: List<HarvestSessionRecord> = emptyList(),
    val unrecognized: List<UnrecognizedHarvestEntry> = emptyList(),
) {
    val days: Set<String> get() = sessions.mapTo(LinkedHashSet()) { it.dayKey }

    fun summarize(
        kind: HarvestKind,
        dayKey: String? = null,
        sessionId: String? = null,
        catalog: HarvestCatalog = HarvestCatalog.EMPTY,
    ): HarvestKindSummary {
        val filtered = sessions.filter { rec ->
            rec.harvestKind == kind &&
                (dayKey == null || rec.dayKey == dayKey) &&
                (sessionId == null || rec.sessionId == sessionId)
        }
        if (filtered.isEmpty()) return HarvestKindSummary(kind = kind)

        var total = 0
        var gold = 0
        var purple = 0
        var normal = 0
        var radiant = 0
        var newCnt = 0
        val speciesMap = LinkedHashMap<String, Int>()
        val radiantMap = LinkedHashMap<String, Int>()
        val hourly = IntArray(24)
        val radiantHourly = IntArray(24)

        for (s in filtered) {
            total += s.totalCount
            gold += s.goldCount
            purple += s.purpleCount
            normal += s.normalCount
            radiant += s.radiantCount
            newCnt += s.newCount
            for ((k, v) in s.speciesCounts) {
                speciesMap[k] = (speciesMap[k] ?: 0) + v
            }
            for ((k, v) in s.radiantSpeciesCounts) {
                radiantMap[k] = (radiantMap[k] ?: 0) + v
            }
            for (h in 0 until minOf(24, s.hourlyCounts.size)) {
                val hTotal = s.hourlyCounts[h].coerceAtLeast(0)
                hourly[h] += hTotal
                val hRad = (s.radiantHourlyCounts.getOrNull(h) ?: 0).coerceIn(0, hTotal)
                radiantHourly[h] += hRad
            }
        }

        var coins = 0L
        for ((name, cnt) in speciesMap) {
            val price = catalog.byName[name]?.price ?: 0
            if (price > 0) coins += price.toLong() * cnt.toLong()
        }

        return HarvestKindSummary(
            kind = kind,
            totalCount = total,
            goldCount = gold,
            purpleCount = purple,
            normalCount = normal,
            radiantCount = radiant,
            newCount = newCnt,
            sessionCount = filtered.size,
            speciesCounts = speciesMap.entries
                .sortedByDescending { it.value }
                .associate { it.key to it.value },
            radiantSpeciesCounts = radiantMap,
            hourlyCounts = hourly.toList(),
            estimatedCoins = coins,
            radiantHourlyCounts = radiantHourly.toList(),
        )
    }

    companion object {
        val EMPTY = HarvestLedgerSnapshot()
    }
}

/**
 * #1099 统计同步每小时快照去重器：
 * - 同一小时桶（`floor(nowMs / 3_600_000)`）内相同快照签名跳过重复同步；
 * - 跨小时边界强制重算，避免小时桶陈旧；
 * - 任务启停时可通过 [markDirty] 触发即时同步。
 */
class StatsHourlySyncDeduplicator {
    private val lock = Any()
    private var lastHourBucket: Long = Long.MIN_VALUE
    private var lastSignature: String? = null

    fun shouldSync(snapshotSignature: String, nowMs: Long): Boolean = synchronized(lock) {
        val bucket = Math.floorDiv(nowMs, HOUR_MS)
        if (bucket == lastHourBucket && snapshotSignature == lastSignature) {
            return false
        }
        lastHourBucket = bucket
        lastSignature = snapshotSignature
        true
    }

    fun markDirty() = synchronized(lock) {
        lastHourBucket = Long.MIN_VALUE
        lastSignature = null
    }

    companion object {
        const val HOUR_MS = 3_600_000L
    }
}
