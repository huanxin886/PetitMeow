package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import java.io.File
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.time.Instant
import java.time.ZoneId
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import timber.log.Timber

const val HARVEST_STATS_SCHEMA_VERSION = 1

val HarvestStatsJson: Json = Json {
    ignoreUnknownKeys = true
    encodeDefaults = true
}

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
 * 常驻收获统计持久化账本（支持钓鱼 / 赶海 / 捕虫分报告 + 未识别拾取原文留存）。
 * 原子写入 `<storageDir>/harvest_ledger.json`，损坏自动回退 `.bak`。
 */
class HarvestStatsStore(
    private val storageDir: File,
    private val catalogProvider: () -> HarvestCatalog = { HarvestCatalog.EMPTY },
    private val clock: () -> Long = System::currentTimeMillis,
    private val zoneId: ZoneId = ZoneId.systemDefault(),
) {
    private val lock = Any()
    private val ledgerFile = File(storageDir, LEDGER_FILE_NAME)
    private val sessionsById = LinkedHashMap<String, HarvestSessionRecord>()
    private val unrecognizedByRaw = LinkedHashMap<String, UnrecognizedHarvestEntry>()
    private val revisionFloorBySession = LinkedHashMap<String, Long>()
    private var lastAcceptedAtUs: Long = 0L
    @Volatile
    private var _persistFailureCount: Int = 0

    val persistFailureCount: Int get() = _persistFailureCount

    private val _state = MutableStateFlow(HarvestLedgerSnapshot.EMPTY)
    val state: StateFlow<HarvestLedgerSnapshot> = _state.asStateFlow()

    private val _commitEvents = MutableSharedFlow<HarvestSessionCommitEvent>(extraBufferCapacity = 64)
    val commitEvents: SharedFlow<HarvestSessionCommitEvent> = _commitEvents.asSharedFlow()

    init {
        reload()
    }

    fun snapshot(): HarvestLedgerSnapshot = synchronized(lock) { _state.value }

    fun reload() {
        synchronized(lock) {
            sessionsById.clear()
            unrecognizedByRaw.clear()
            lastAcceptedAtUs = 0L
            val bakFile = File(storageDir, "$LEDGER_FILE_NAME.bak")
            val parsed = readLedgerOrNull(ledgerFile) ?: readLedgerOrNull(bakFile)
            if (parsed != null && parsed.schemaVersion > 0) {
                lastAcceptedAtUs = parsed.lastAcceptedAtUs.coerceAtLeast(0L)
                for (s in parsed.sessions) {
                    if (s.sessionId.isBlank() || s.dayKey.isBlank()) continue
                    sessionsById[s.sessionId] = s
                }
                for (u in parsed.unrecognized) {
                    if (u.rawText.isBlank()) continue
                    unrecognizedByRaw[u.rawText] = u
                }
            }
            publishLocked()
        }
    }

    /** 记录一条收获事件；若传入 rawText 未在目录命中则入账「未识别」并保留原文。 */
    fun recordHarvestItem(
        rawText: String,
        kindHint: HarvestKind? = null,
        rarityOverride: String? = null,
        isRadiant: Boolean = false,
        isNew: Boolean = false,
        sessionId: String? = null,
        timestampMs: Long = clock(),
        runId: String? = null,
    ): Boolean {
        val trimmed = rawText.trim()
        if (trimmed.isEmpty()) return false
        val catalog = catalogProvider()
        val match = catalog.match(trimmed, kindHint)
        val emitted = ArrayList<HarvestSessionCommitEvent>(2)
        val ok = synchronized(lock) {
            if (!match.matched || match.species == null) {
                val prevUnrec = unrecognizedByRaw[trimmed]
                unrecognizedByRaw[trimmed] = UnrecognizedHarvestEntry(
                    rawText = trimmed,
                    count = (prevUnrec?.count ?: 0) + 1,
                    lastSeenAtMs = timestampMs,
                    kindHint = kindHint?.wire.orEmpty(),
                )
                pruneUnrecognizedLocked()
                if (!persistLocked(timestampMs)) {
                    _persistFailureCount += 1
                    if (prevUnrec != null) unrecognizedByRaw[trimmed] = prevUnrec else unrecognizedByRaw.remove(trimmed)
                    return@synchronized false
                }
                publishLocked(timestampMs)
                return@synchronized false
            }

            val sp = match.species
            val dayKey = serverGameDayKey(timestampMs, zoneId)
            val hour = Instant.ofEpochMilli(timestampMs).atZone(zoneId).hour.coerceIn(0, 23)
            val rawSid = sessionId?.takeIf { it.isNotBlank() } ?: "harvest_${sp.kind}_$dayKey"
            val normRunId = runId?.takeIf { it.isNotBlank() }

            // #1114 跨 06:00 游戏日自动切分：若同名 sessionId 仍挂在旧游戏日，先封口旧切片再开启新日切片
            var targetSid = rawSid
            var parentSid: String? = null
            var rolledPrevKey: String? = null
            var rolledPrevBackup: HarvestSessionRecord? = null
            val existingSameId = sessionsById[rawSid]
            if (existingSameId != null && existingSameId.dayKey != dayKey) {
                targetSid = "${rawSid}__d$dayKey"
                parentSid = existingSameId.parentSessionId ?: rawSid
                if (existingSameId.status == FishingSessionRecord.STATUS_RUNNING) {
                    rolledPrevKey = rawSid
                    rolledPrevBackup = existingSameId
                    val closedRev = nextRevisionLocked(rawSid, existingSameId.revision)
                    val closed = existingSameId.copy(
                        status = FishingSessionRecord.STATUS_COMPLETED,
                        endedAtMs = existingSameId.endedAtMs ?: timestampMs,
                        updatedAtMs = maxOf(existingSameId.updatedAtMs, timestampMs),
                        rolloverSplit = true,
                        revision = closedRev,
                    )
                    sessionsById[rawSid] = closed
                    emitted.add(
                        HarvestSessionCommitEvent(
                            runId = closed.runId ?: normRunId,
                            dayKey = closed.dayKey,
                            sessionId = closed.sessionId,
                            revision = closed.revision,
                            scene = closed.kind,
                            reason = "rollover",
                            status = closed.status,
                            catches = closed.totalCount,
                            occurredAtMs = timestampMs,
                        ),
                    )
                }
            }

            val prev = sessionsById[targetSid]
            val rarity = (rarityOverride?.takeIf { it.isNotBlank() } ?: sp.rarity).lowercase()

            val nextSpecies = LinkedHashMap(prev?.speciesCounts.orEmpty())
            nextSpecies[sp.name] = (nextSpecies[sp.name] ?: 0) + 1

            val nextRadiant = LinkedHashMap(prev?.radiantSpeciesCounts.orEmpty())
            if (isRadiant) {
                nextRadiant[sp.name] = (nextRadiant[sp.name] ?: 0) + 1
            }

            val hourly = IntArray(24) { idx -> prev?.hourlyCounts?.getOrNull(idx) ?: 0 }
            hourly[hour] += 1

            val nextRev = nextRevisionLocked(targetSid, prev?.revision ?: 0L)
            val updated = HarvestSessionRecord(
                sessionId = targetSid,
                dayKey = dayKey,
                kind = sp.kind,
                startedAtMs = prev?.startedAtMs ?: timestampMs,
                updatedAtMs = timestampMs,
                endedAtMs = prev?.endedAtMs,
                status = prev?.status ?: FishingSessionRecord.STATUS_RUNNING,
                revision = nextRev,
                runId = normRunId ?: prev?.runId,
                parentSessionId = parentSid ?: prev?.parentSessionId,
                rolloverSplit = prev?.rolloverSplit ?: false,
                totalCount = (prev?.totalCount ?: 0) + 1,
                goldCount = (prev?.goldCount ?: 0) + if (rarity == "gold") 1 else 0,
                purpleCount = (prev?.purpleCount ?: 0) + if (rarity == "purple") 1 else 0,
                normalCount = (prev?.normalCount ?: 0) + if (rarity != "gold" && rarity != "purple") 1 else 0,
                radiantCount = (prev?.radiantCount ?: 0) + if (isRadiant) 1 else 0,
                newCount = (prev?.newCount ?: 0) + if (isNew) 1 else 0,
                speciesCounts = nextSpecies,
                radiantSpeciesCounts = nextRadiant,
                hourlyCounts = hourly.toList(),
            )
            sessionsById[targetSid] = updated
            if (!persistLocked(timestampMs)) {
                // #1114 写盘失败严格回滚内存，保留上次已提交快照，绝不对外发布未落账收获
                _persistFailureCount += 1
                if (prev != null) sessionsById[targetSid] = prev else sessionsById.remove(targetSid)
                if (rolledPrevKey != null && rolledPrevBackup != null) {
                    sessionsById[rolledPrevKey] = rolledPrevBackup
                }
                emitted.clear()
                return@synchronized false
            }
            revisionFloorBySession[targetSid] = updated.revision
            if (rolledPrevKey != null) {
                sessionsById[rolledPrevKey]?.let { revisionFloorBySession[rolledPrevKey] = it.revision }
            }
            publishLocked(timestampMs)
            emitted.add(
                HarvestSessionCommitEvent(
                    runId = updated.runId,
                    dayKey = updated.dayKey,
                    sessionId = updated.sessionId,
                    revision = updated.revision,
                    scene = updated.kind,
                    reason = "catch",
                    status = updated.status,
                    catches = updated.totalCount,
                    occurredAtMs = timestampMs,
                ),
            )
            true
        }
        for (ev in emitted) {
            _commitEvents.tryEmit(ev)
        }
        return ok
    }

    private fun nextRevisionLocked(sessionId: String, currentRevision: Long): Long {
        val floor = revisionFloorBySession[sessionId] ?: 0L
        return maxOf(currentRevision, floor) + 1L
    }

    /**
     * #1099 迟到图鉴/焕彩补录（`mode="upgrade"`）：
     * 绝不新建零收获场次，也不增加总数或物种数；仅当当前游戏日已存在活跃场次且包含该物种时，
     * 原地补记焕彩/新图鉴标记，避免跨 06:00 日切或切号后残留事件污染新日账本。
     */
    fun upgradeHarvestItem(
        rawText: String,
        kindHint: HarvestKind? = null,
        isRadiant: Boolean = false,
        isNew: Boolean = false,
        sessionId: String? = null,
        timestampMs: Long = clock(),
    ): Boolean {
        val trimmed = rawText.trim()
        if (trimmed.isEmpty() || (!isRadiant && !isNew)) return false
        val catalog = catalogProvider()
        val match = catalog.match(trimmed, kindHint)
        if (!match.matched || match.species == null) return false
        val sp = match.species
        val todayKey = serverGameDayKey(timestampMs, zoneId)
        synchronized(lock) {
            val targetSid = sessionId?.takeIf { it.isNotBlank() }
            val candidate = if (targetSid != null) {
                sessionsById[targetSid]?.takeIf { it.dayKey == todayKey }
            } else {
                sessionsById.values.lastOrNull { it.kind == sp.kind && it.dayKey == todayKey }
            } ?: return false

            val currentSpeciesCount = candidate.speciesCounts[sp.name] ?: 0
            if (currentSpeciesCount <= 0) return false

            val nextRadiantMap = LinkedHashMap(candidate.radiantSpeciesCounts)
            val prevSpeciesRadiant = nextRadiantMap[sp.name] ?: 0
            val addRadiant = isRadiant && prevSpeciesRadiant < currentSpeciesCount
            if (addRadiant) {
                nextRadiantMap[sp.name] = prevSpeciesRadiant + 1
            }
            val nextRadiantTotal = candidate.radiantCount + if (addRadiant) 1 else 0
            val nextNewTotal = candidate.newCount + if (isNew && candidate.newCount < candidate.totalCount) 1 else 0
            if (nextRadiantTotal == candidate.radiantCount && nextNewTotal == candidate.newCount) {
                return false
            }

            val nextRev = nextRevisionLocked(candidate.sessionId, candidate.revision)
            val upgraded = candidate.copy(
                updatedAtMs = maxOf(candidate.updatedAtMs, timestampMs),
                revision = nextRev,
                radiantCount = nextRadiantTotal,
                newCount = nextNewTotal,
                radiantSpeciesCounts = nextRadiantMap,
            )
            sessionsById[candidate.sessionId] = upgraded
            if (!persistLocked(timestampMs)) {
                _persistFailureCount += 1
                sessionsById[candidate.sessionId] = candidate
                return false
            }
            revisionFloorBySession[candidate.sessionId] = upgraded.revision
            publishLocked(timestampMs)
            _commitEvents.tryEmit(
                HarvestSessionCommitEvent(
                    runId = upgraded.runId,
                    dayKey = upgraded.dayKey,
                    sessionId = upgraded.sessionId,
                    revision = upgraded.revision,
                    scene = upgraded.kind,
                    reason = "upgrade",
                    status = upgraded.status,
                    catches = upgraded.totalCount,
                    occurredAtMs = timestampMs,
                ),
            )
            return true
        }
    }

    /**
     * #1099 显式空场次快照复位（`session_id="empty"`）：
     * 清理当前游戏日同分类旧场次，防止切号/跨日后同场景残留旧计数。
     */
    fun resetEmptySessionForKind(
        kind: HarvestKind,
        timestampMs: Long = clock(),
    ): Boolean {
        val todayKey = serverGameDayKey(timestampMs, zoneId)
        synchronized(lock) {
            val removed = sessionsById.entries.removeIf { (_, rec) ->
                rec.harvestKind == kind && rec.dayKey == todayKey
            }
            if (removed) {
                persistLocked(timestampMs)
                publishLocked(timestampMs)
            }
            return removed
        }
    }

    fun onMetric(payload: ParsedMetricPayload) {
        if (payload.phase !in HARVEST_METRIC_PHASES) return
        val nowMs = clock()
        val atUs = extractAtUs(payload)
        if (atUs != null && atUs > 0L) {
            synchronized(lock) {
                if (atUs <= lastAcceptedAtUs) {
                    return
                }
            }
        }
        var accepted = false
        when (payload.phase) {
            PHASE_HARVEST_SESSION_RESET -> {
                val kind = HarvestKind.fromWire(payload.extras["kind"]) ?: return
                val sid = payload.extras["session_id"]?.trim().orEmpty()
                if (sid == EMPTY_SESSION_ID) {
                    resetEmptySessionForKind(kind, nowMs)
                    accepted = true
                }
            }
            PHASE_HARVEST_ITEM -> {
                val sid = payload.extras["session_id"]?.trim()
                val caughtRaw = payload.extras["caught"]?.trim()?.lowercase()
                if (caughtRaw == "false" || caughtRaw == "0") {
                    // #1099 仅显式 session_id="empty" 才清理同场景当前日统计；传统 caught=false 保留已确认总数
                    if (sid == EMPTY_SESSION_ID) {
                        val kind = HarvestKind.fromWire(payload.extras["kind"]) ?: return
                        resetEmptySessionForKind(kind, nowMs)
                        accepted = true
                    }
                } else {
                    val raw = payload.extras["species"]
                        ?: payload.extras["raw_text"]
                        ?: return
                    val kindHint = HarvestKind.fromWire(payload.extras["kind"])
                    val rarity = payload.extras["rarity"]
                    val isRadiant = payload.extras["is_radiant"] == "true" || payload.extras["radiant"] == "1"
                    val isNew = payload.extras["is_new"] == "true" || payload.extras["new"] == "1"
                    val runId = payload.extras["run_id"]?.trim()?.takeIf { it.isNotEmpty() }
                    val mode = payload.extras["mode"]?.trim()?.lowercase().orEmpty()
                    if (mode == MODE_UPGRADE) {
                        upgradeHarvestItem(
                            rawText = raw,
                            kindHint = kindHint,
                            isRadiant = isRadiant,
                            isNew = isNew,
                            sessionId = sid,
                            timestampMs = nowMs,
                        )
                        accepted = true
                    } else {
                        accepted = recordHarvestItem(
                            rawText = raw,
                            kindHint = kindHint,
                            rarityOverride = rarity,
                            isRadiant = isRadiant,
                            isNew = isNew,
                            sessionId = sid,
                            timestampMs = nowMs,
                            runId = runId,
                        )
                    }
                }
            }
            PHASE_HARVEST_SESSION_END -> {
                val sid = payload.extras["session_id"]?.takeIf { it.isNotBlank() } ?: return
                val endStatus = payload.extras["status"]?.trim()?.takeIf { it.isNotEmpty() }
                    ?: FishingSessionRecord.STATUS_COMPLETED
                var endEvent: HarvestSessionCommitEvent? = null
                synchronized(lock) {
                    val prev = sessionsById[sid] ?: return
                    val nextRev = nextRevisionLocked(sid, prev.revision)
                    val ended = prev.copy(
                        updatedAtMs = nowMs,
                        endedAtMs = nowMs,
                        status = endStatus,
                        revision = nextRev,
                    )
                    sessionsById[sid] = ended
                    val prevAtUs = lastAcceptedAtUs
                    if (atUs != null && atUs > lastAcceptedAtUs) {
                        lastAcceptedAtUs = atUs
                    }
                    if (!persistLocked(nowMs)) {
                        _persistFailureCount += 1
                        sessionsById[sid] = prev
                        lastAcceptedAtUs = prevAtUs
                        return
                    }
                    revisionFloorBySession[sid] = ended.revision
                    publishLocked(nowMs)
                    endEvent = HarvestSessionCommitEvent(
                        runId = ended.runId,
                        dayKey = ended.dayKey,
                        sessionId = ended.sessionId,
                        revision = ended.revision,
                        scene = ended.kind,
                        reason = "finish",
                        status = ended.status,
                        catches = ended.totalCount,
                        occurredAtMs = nowMs,
                    )
                }
                endEvent?.let { _commitEvents.tryEmit(it) }
                return
            }
        }
        if (accepted && atUs != null && atUs > 0L) {
            synchronized(lock) {
                if (atUs > lastAcceptedAtUs) {
                    lastAcceptedAtUs = atUs
                    persistLocked(nowMs)
                }
            }
        }
    }

    private fun extractAtUs(payload: ParsedMetricPayload): Long? {
        val fromCounter = payload.counters["at_us"] ?: payload.counters["at"]
        if (fromCounter != null && fromCounter.isFinite() && fromCounter > 0.0) {
            return fromCounter.toLong()
        }
        return payload.extras["at_us"]?.toLongOrNull() ?: payload.extras["at"]?.toLongOrNull()
    }

    fun clearAll(): Boolean = synchronized(lock) {
        sessionsById.clear()
        unrecognizedByRaw.clear()
        val ok = persistLocked(clock())
        publishLocked()
        ok
    }

    fun clearKind(kind: HarvestKind): Boolean = synchronized(lock) {
        val removed = sessionsById.entries.removeIf { it.value.harvestKind == kind }
        if (removed) {
            persistLocked(clock())
            publishLocked()
        }
        removed
    }

    fun clearUnrecognized(): Boolean = synchronized(lock) {
        if (unrecognizedByRaw.isEmpty()) return false
        unrecognizedByRaw.clear()
        val ok = persistLocked(clock())
        publishLocked()
        ok
    }

    fun deleteDay(dayKey: String): Boolean = synchronized(lock) {
        val removed = sessionsById.entries.removeIf { it.value.dayKey == dayKey }
        if (removed) {
            persistLocked(clock())
            publishLocked()
        }
        removed
    }

    fun deleteSession(sessionId: String): Boolean = synchronized(lock) {
        if (sessionsById.remove(sessionId) == null) return false
        persistLocked(clock())
        publishLocked()
        true
    }

    private fun pruneUnrecognizedLocked() {
        if (unrecognizedByRaw.size <= MAX_UNRECOGNIZED_ENTRIES) return
        val sorted = unrecognizedByRaw.values.sortedByDescending { it.lastSeenAtMs }
        unrecognizedByRaw.clear()
        for (entry in sorted.take(MAX_UNRECOGNIZED_ENTRIES)) {
            unrecognizedByRaw[entry.rawText] = entry
        }
    }

    private fun readLedgerOrNull(file: File): HarvestLedgerFile? {
        if (!file.exists()) return null
        return runCatching {
            val raw = file.readText(Charsets.UTF_8)
            if (raw.isBlank()) null else HarvestStatsJson.decodeFromString<HarvestLedgerFile>(raw)
        }.onFailure { err ->
            Timber.w(err, "Failed to read harvest stats ledger %s", file.absolutePath)
        }.getOrNull()
    }

    private fun persistLocked(nowMs: Long): Boolean {
        return runCatching {
            if (!storageDir.exists()) storageDir.mkdirs()
            val payload = HarvestLedgerFile(
                schemaVersion = HARVEST_STATS_SCHEMA_VERSION,
                updatedAtMs = nowMs,
                lastAcceptedAtUs = lastAcceptedAtUs,
                sessions = sessionsById.values.sortedByDescending { it.updatedAtMs },
                unrecognized = unrecognizedByRaw.values.sortedByDescending { it.lastSeenAtMs },
            )
            val encoded = HarvestStatsJson.encodeToString(HarvestLedgerFile.serializer(), payload)
            val tmpFile = File(storageDir, "$LEDGER_FILE_NAME.tmp")
            val bakFile = File(storageDir, "$LEDGER_FILE_NAME.bak")
            tmpFile.writeText(encoded, Charsets.UTF_8)
            if (ledgerFile.exists()) {
                runCatching { ledgerFile.copyTo(bakFile, overwrite = true) }
            }
            try {
                Files.move(
                    tmpFile.toPath(),
                    ledgerFile.toPath(),
                    StandardCopyOption.REPLACE_EXISTING,
                    StandardCopyOption.ATOMIC_MOVE,
                )
            } catch (_: AtomicMoveNotSupportedException) {
                Files.move(tmpFile.toPath(), ledgerFile.toPath(), StandardCopyOption.REPLACE_EXISTING)
            }
            true
        }.onFailure { err ->
            Timber.w(err, "Failed to persist harvest stats ledger %s", ledgerFile.absolutePath)
        }.getOrDefault(false)
    }

    private fun publishLocked(nowMs: Long = clock()) {
        _state.value = HarvestLedgerSnapshot(
            updatedAtMs = nowMs,
            sessions = sessionsById.values.sortedByDescending { it.updatedAtMs },
            unrecognized = unrecognizedByRaw.values.sortedByDescending { it.lastSeenAtMs },
        )
    }

    companion object {
        const val LEDGER_FILE_NAME = "harvest_ledger.json"
        const val MAX_UNRECOGNIZED_ENTRIES = 200
        const val PHASE_HARVEST_SESSION_START = "harvest_session_start"
        const val PHASE_HARVEST_ITEM = "harvest_item"
        const val PHASE_HARVEST_SESSION_END = "harvest_session_end"
        const val PHASE_HARVEST_SESSION_RESET = "harvest_session_reset"
        const val EMPTY_SESSION_ID = "empty"
        const val MODE_UPGRADE = "upgrade"

        val HARVEST_METRIC_PHASES: Set<String> = setOf(
            PHASE_HARVEST_SESSION_START,
            PHASE_HARVEST_ITEM,
            PHASE_HARVEST_SESSION_END,
            PHASE_HARVEST_SESSION_RESET,
        )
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

/** 进程级常驻收获统计总线，与 [FishingStatsBus] 对称。 */
object HarvestStatsBus {
    private const val MAX_PENDING_BEFORE_INIT = 256

    private val lock = Any()
    private var store: HarvestStatsStore? = null
    private var catalogProvider: () -> HarvestCatalog = { HarvestCatalog.EMPTY }
    private var clockProvider: () -> Long = System::currentTimeMillis
    private var zoneProvider: ZoneId = ZoneId.systemDefault()
    private val pendingBeforeInit = ArrayList<ParsedMetricPayload>()

    private val _state = MutableStateFlow(HarvestLedgerSnapshot.EMPTY)
    val state: StateFlow<HarvestLedgerSnapshot> = _state.asStateFlow()

    fun initialize(
        storageDir: File,
        catalogProvider: () -> HarvestCatalog = { HarvestCatalog.EMPTY },
        clock: () -> Long = System::currentTimeMillis,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): HarvestStatsStore {
        val created = HarvestStatsStore(
            storageDir = storageDir,
            catalogProvider = catalogProvider,
            clock = clock,
            zoneId = zoneId,
        )
        synchronized(lock) {
            this.catalogProvider = catalogProvider
            this.clockProvider = clock
            this.zoneProvider = zoneId
            store = created
            if (pendingBeforeInit.isNotEmpty()) {
                for (p in pendingBeforeInit) created.onMetric(p)
                pendingBeforeInit.clear()
            }
            _state.value = created.state.value
        }
        return created
    }

    /** 切换多账号账本目录时原地重建底层 store 并刷新流。 */
    fun switchStorageDir(storageDir: File): HarvestStatsStore = synchronized(lock) {
        val created = HarvestStatsStore(
            storageDir = storageDir,
            catalogProvider = catalogProvider,
            clock = clockProvider,
            zoneId = zoneProvider,
        )
        store = created
        _state.value = created.state.value
        created
    }

    fun onMetric(payload: ParsedMetricPayload) {
        if (payload.phase !in HarvestStatsStore.HARVEST_METRIC_PHASES) return
        synchronized(lock) {
            val active = store
            if (active == null) {
                if (pendingBeforeInit.size < MAX_PENDING_BEFORE_INIT) {
                    pendingBeforeInit.add(payload)
                }
                return
            }
            runCatching {
                active.onMetric(payload)
                _state.value = active.state.value
            }.onFailure { err ->
                Timber.w(err, "HarvestStatsBus.onMetric failed for phase=%s", payload.phase)
            }
        }
    }

    fun clearAll(): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.clearAll()
        _state.value = active.state.value
        ok
    }

    fun clearKind(kind: HarvestKind): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.clearKind(kind)
        _state.value = active.state.value
        ok
    }

    fun clearUnrecognized(): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.clearUnrecognized()
        _state.value = active.state.value
        ok
    }

    fun deleteDay(dayKey: String): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.deleteDay(dayKey)
        _state.value = active.state.value
        ok
    }

    fun deleteSession(sessionId: String): Boolean = synchronized(lock) {
        val active = store ?: return false
        val ok = active.deleteSession(sessionId)
        _state.value = active.state.value
        ok
    }

    fun currentStore(): HarvestStatsStore? = synchronized(lock) { store }

    internal fun resetForTest() {
        synchronized(lock) {
            store = null
            pendingBeforeInit.clear()
            _state.value = HarvestLedgerSnapshot.EMPTY
        }
    }
}
