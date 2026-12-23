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
) {
    val harvestKind: HarvestKind get() = HarvestKind.fromWire(kind) ?: HarvestKind.SHORE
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
) {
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
                hourly[h] += s.hourlyCounts[h]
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
