package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicReadResult
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import java.time.Instant
import java.time.ZoneId
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.asStateFlow
import timber.log.Timber

/**
 * 常驻收获统计持久化账本（支持钓鱼 / 赶海 / 捕虫分报告 + 未识别拾取原文留存）。
 * 依托 M0 [AtomicFileStore] 原子写入 `<storageDir>/harvest_ledger.json`，主坏回退 `.bak`、双损坏留证隔离。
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

    private val _lastStorageError = MutableStateFlow<StorageErrorInfo?>(null)
    val lastStorageError: StateFlow<StorageErrorInfo?> = _lastStorageError.asStateFlow()

    @Volatile
    private var persistBlocked: Boolean = false
    val isPersistBlocked: Boolean get() = persistBlocked

    internal val storageDirectory: File
        get() = storageDir

    init {
        reload()
    }

    fun snapshot(): HarvestLedgerSnapshot = synchronized(lock) { _state.value }

    fun reload() {
        synchronized(lock) {
            sessionsById.clear()
            unrecognizedByRaw.clear()
            revisionFloorBySession.clear()
            lastAcceptedAtUs = 0L
            val nowMs = clock()
            val parsed = when (
                val read = AtomicFileStore.readText(
                    primaryFile = ledgerFile,
                    nowEpochMs = nowMs,
                    decoder = ::decodeValidLedger,
                )
            ) {
                AtomicReadResult.NotFound -> {
                    persistBlocked = false
                    _lastStorageError.value = null
                    null
                }
                is AtomicReadResult.Loaded -> {
                    persistBlocked = false
                    _lastStorageError.value = null
                    read.value
                }
                is AtomicReadResult.RecoveredFromBackup -> {
                    persistBlocked = false
                    Timber.w(read.primaryError, "HarvestStatsStore recovered from .bak: %s", read.message)
                    _lastStorageError.value = read.toErrorInfo(nowMs)
                    read.value
                }
                is AtomicReadResult.Corrupted -> {
                    persistBlocked = read.isDualCorruption
                    Timber.e(
                        read.primaryError,
                        "HarvestStatsStore corruption [%s] dual=%s: %s",
                        read.errorCode,
                        read.isDualCorruption,
                        read.message,
                    )
                    _lastStorageError.value = read.toErrorInfo(nowMs)
                    null
                }
            }
            if (parsed != null) {
                lastAcceptedAtUs = parsed.lastAcceptedAtUs.coerceAtLeast(0L)
                for (s in parsed.sessions) {
                    if (s.sessionId.isBlank() || s.dayKey.isBlank()) continue
                    sessionsById[s.sessionId] = s
                    revisionFloorBySession[s.sessionId] = maxOf(
                        revisionFloorBySession[s.sessionId] ?: 0L,
                        s.revision,
                    )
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
        val emitted = ArrayList<HarvestSessionCommitEvent>(2)
        val ok = synchronized(lock) {
            recordHarvestItemLocked(
                rawText = rawText,
                kindHint = kindHint,
                rarityOverride = rarityOverride,
                isRadiant = isRadiant,
                isNew = isNew,
                sessionId = sessionId,
                timestampMs = timestampMs,
                runId = runId,
                pendingAtUs = null,
                emitted = emitted,
            )
        }
        for (ev in emitted) {
            _commitEvents.tryEmit(ev)
        }
        return ok
    }

    private fun recordHarvestItemLocked(
        rawText: String,
        kindHint: HarvestKind?,
        rarityOverride: String?,
        isRadiant: Boolean,
        isNew: Boolean,
        sessionId: String?,
        timestampMs: Long,
        runId: String?,
        pendingAtUs: Long?,
        emitted: MutableList<HarvestSessionCommitEvent>,
    ): Boolean {
        val trimmed = rawText.trim()
        if (trimmed.isEmpty()) return false
        val catalog = catalogProvider()
        val match = catalog.match(trimmed, kindHint)
        val prevAtUs = lastAcceptedAtUs
        if (!match.matched || match.species == null) {
            val prevUnrec = unrecognizedByRaw[trimmed]
            unrecognizedByRaw[trimmed] = UnrecognizedHarvestEntry(
                rawText = trimmed,
                count = (prevUnrec?.count ?: 0) + 1,
                lastSeenAtMs = timestampMs,
                kindHint = kindHint?.wire.orEmpty(),
            )
            pruneUnrecognizedLocked()
            if (pendingAtUs != null && pendingAtUs > lastAcceptedAtUs) {
                lastAcceptedAtUs = pendingAtUs
            }
            if (!persistLocked(timestampMs)) {
                _persistFailureCount += 1
                if (prevUnrec != null) unrecognizedByRaw[trimmed] = prevUnrec else unrecognizedByRaw.remove(trimmed)
                lastAcceptedAtUs = prevAtUs
                return false
            }
            publishLocked(timestampMs)
            return false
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
        if (pendingAtUs != null && pendingAtUs > lastAcceptedAtUs) {
            lastAcceptedAtUs = pendingAtUs
        }
        if (!persistLocked(timestampMs)) {
            // #1114 写盘失败严格回滚内存与水位游标，保留上次已提交快照，绝不对外发布未落账收获
            _persistFailureCount += 1
            if (prev != null) sessionsById[targetSid] = prev else sessionsById.remove(targetSid)
            if (rolledPrevKey != null && rolledPrevBackup != null) {
                sessionsById[rolledPrevKey] = rolledPrevBackup
            }
            lastAcceptedAtUs = prevAtUs
            emitted.clear()
            return false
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
        return true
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
        val emitted = ArrayList<HarvestSessionCommitEvent>(1)
        val ok = synchronized(lock) {
            upgradeHarvestItemLocked(
                rawText = rawText,
                kindHint = kindHint,
                isRadiant = isRadiant,
                isNew = isNew,
                sessionId = sessionId,
                timestampMs = timestampMs,
                pendingAtUs = null,
                emitted = emitted,
            )
        }
        for (ev in emitted) {
            _commitEvents.tryEmit(ev)
        }
        return ok
    }

    private fun upgradeHarvestItemLocked(
        rawText: String,
        kindHint: HarvestKind?,
        isRadiant: Boolean,
        isNew: Boolean,
        sessionId: String?,
        timestampMs: Long,
        pendingAtUs: Long?,
        emitted: MutableList<HarvestSessionCommitEvent>,
    ): Boolean {
        val trimmed = rawText.trim()
        if (trimmed.isEmpty() || (!isRadiant && !isNew)) return false
        val catalog = catalogProvider()
        val match = catalog.match(trimmed, kindHint)
        if (!match.matched || match.species == null) return false
        val sp = match.species
        val todayKey = serverGameDayKey(timestampMs, zoneId)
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
        val prevAtUs = lastAcceptedAtUs
        sessionsById[candidate.sessionId] = upgraded
        if (pendingAtUs != null && pendingAtUs > lastAcceptedAtUs) {
            lastAcceptedAtUs = pendingAtUs
        }
        if (!persistLocked(timestampMs)) {
            _persistFailureCount += 1
            sessionsById[candidate.sessionId] = candidate
            lastAcceptedAtUs = prevAtUs
            return false
        }
        revisionFloorBySession[candidate.sessionId] = upgraded.revision
        publishLocked(timestampMs)
        emitted.add(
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

    /**
     * #1099 显式空场次快照复位（`session_id="empty"`）：
     * 清理当前游戏日同分类旧场次，防止切号/跨日后同场景残留旧计数。
     */
    fun resetEmptySessionForKind(
        kind: HarvestKind,
        timestampMs: Long = clock(),
    ): Boolean = synchronized(lock) {
        resetEmptySessionForKindLocked(kind = kind, timestampMs = timestampMs, pendingAtUs = null)
    }

    private fun resetEmptySessionForKindLocked(
        kind: HarvestKind,
        timestampMs: Long,
        pendingAtUs: Long?,
    ): Boolean {
        val todayKey = serverGameDayKey(timestampMs, zoneId)
        val prevSessions = LinkedHashMap(sessionsById)
        val prevAtUs = lastAcceptedAtUs
        val removed = sessionsById.entries.removeIf { (_, rec) ->
            rec.harvestKind == kind && rec.dayKey == todayKey
        }
        val nextAtUs = pendingAtUs?.takeIf { it > lastAcceptedAtUs }
        if (!removed && nextAtUs == null) return false
        if (nextAtUs != null) {
            lastAcceptedAtUs = nextAtUs
        }
        if (!persistLocked(timestampMs)) {
            _persistFailureCount += 1
            sessionsById.clear()
            sessionsById.putAll(prevSessions)
            lastAcceptedAtUs = prevAtUs
            return false
        }
        if (removed) {
            publishLocked(timestampMs)
        }
        return removed
    }

    fun onMetric(payload: ParsedMetricPayload) {
        if (payload.phase !in HARVEST_METRIC_PHASES) return
        val nowMs = clock()
        val atUs = extractAtUs(payload)?.takeIf { it > 0L }
        val emitted = ArrayList<HarvestSessionCommitEvent>(2)
        synchronized(lock) {
            if (atUs != null && atUs <= lastAcceptedAtUs) {
                return
            }
            when (payload.phase) {
                PHASE_HARVEST_SESSION_RESET -> {
                    val kind = HarvestKind.fromWire(payload.extras["kind"]) ?: return
                    val sid = payload.extras["session_id"]?.trim().orEmpty()
                    if (sid == EMPTY_SESSION_ID) {
                        resetEmptySessionForKindLocked(kind = kind, timestampMs = nowMs, pendingAtUs = atUs)
                    }
                }
                PHASE_HARVEST_ITEM -> {
                    val sid = payload.extras["session_id"]?.trim()
                    val caughtRaw = payload.extras["caught"]?.trim()?.lowercase()
                    if (caughtRaw == "false" || caughtRaw == "0") {
                        // #1099 仅显式 session_id="empty" 才清理同场景当前日统计；传统 caught=false 保留已确认总数
                        if (sid == EMPTY_SESSION_ID) {
                            val kind = HarvestKind.fromWire(payload.extras["kind"]) ?: return
                            resetEmptySessionForKindLocked(kind = kind, timestampMs = nowMs, pendingAtUs = atUs)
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
                            upgradeHarvestItemLocked(
                                rawText = raw,
                                kindHint = kindHint,
                                isRadiant = isRadiant,
                                isNew = isNew,
                                sessionId = sid,
                                timestampMs = nowMs,
                                pendingAtUs = atUs,
                                emitted = emitted,
                            )
                        } else {
                            recordHarvestItemLocked(
                                rawText = raw,
                                kindHint = kindHint,
                                rarityOverride = rarity,
                                isRadiant = isRadiant,
                                isNew = isNew,
                                sessionId = sid,
                                timestampMs = nowMs,
                                runId = runId,
                                pendingAtUs = atUs,
                                emitted = emitted,
                            )
                        }
                    }
                }
                PHASE_HARVEST_SESSION_END -> {
                    val sid = payload.extras["session_id"]?.takeIf { it.isNotBlank() } ?: return
                    val endStatus = payload.extras["status"]?.trim()?.takeIf { it.isNotEmpty() }
                        ?: FishingSessionRecord.STATUS_COMPLETED
                    val prev = sessionsById[sid] ?: return
                    val nextRev = nextRevisionLocked(sid, prev.revision)
                    val ended = prev.copy(
                        updatedAtMs = nowMs,
                        endedAtMs = nowMs,
                        status = endStatus,
                        revision = nextRev,
                    )
                    val prevAtUs = lastAcceptedAtUs
                    sessionsById[sid] = ended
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
                    emitted.add(
                        HarvestSessionCommitEvent(
                            runId = ended.runId,
                            dayKey = ended.dayKey,
                            sessionId = ended.sessionId,
                            revision = ended.revision,
                            scene = ended.kind,
                            reason = "finish",
                            status = ended.status,
                            catches = ended.totalCount,
                            occurredAtMs = nowMs,
                        ),
                    )
                }
            }
        }
        for (ev in emitted) {
            _commitEvents.tryEmit(ev)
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
        val prevBlocked = persistBlocked
        val prevSessions = LinkedHashMap(sessionsById)
        val prevUnrec = LinkedHashMap(unrecognizedByRaw)
        val prevAtUs = lastAcceptedAtUs
        sessionsById.clear()
        unrecognizedByRaw.clear()
        lastAcceptedAtUs = 0L
        persistBlocked = false
        val ok = persistLocked(clock())
        if (!ok) {
            sessionsById.putAll(prevSessions)
            unrecognizedByRaw.putAll(prevUnrec)
            lastAcceptedAtUs = prevAtUs
            persistBlocked = prevBlocked
        } else {
            _lastStorageError.value = null
        }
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

    private fun decodeValidLedger(raw: String): HarvestLedgerFile {
        val parsed = HarvestStatsJson.decodeFromString<HarvestLedgerFile>(raw)
        require(parsed.schemaVersion > 0) { "Invalid harvest ledger schemaVersion=${parsed.schemaVersion}" }
        return parsed
    }

    private fun isValidLedgerJson(raw: String): Boolean =
        runCatching { decodeValidLedger(raw) }.isSuccess

    private fun persistLocked(nowMs: Long): Boolean {
        if (persistBlocked) {
            Timber.e("Blocked harvest ledger persist due to unresolved dual corruption: %s", ledgerFile.absolutePath)
            return false
        }
        val payload = HarvestLedgerFile(
            schemaVersion = HARVEST_STATS_SCHEMA_VERSION,
            updatedAtMs = nowMs,
            lastAcceptedAtUs = lastAcceptedAtUs,
            sessions = sessionsById.values.sortedByDescending { it.updatedAtMs },
            unrecognized = unrecognizedByRaw.values.sortedByDescending { it.lastSeenAtMs },
        )
        val encoded = runCatching {
            HarvestStatsJson.encodeToString(HarvestLedgerFile.serializer(), payload)
        }.onFailure { err ->
            Timber.w(err, "Failed to encode harvest stats ledger")
        }.getOrNull() ?: return false

        val result = AtomicFileStore.writeTextAtomic(
            target = ledgerFile,
            content = encoded,
            maintainBackup = true,
            existingValidator = ::isValidLedgerJson,
        )
        if (!result.ok) {
            Timber.w(result.cause, "Failed to persist harvest stats ledger [%s]: %s", result.errorCode, result.errorMessage)
            _lastStorageError.value = result.toErrorInfo(nowMs)
            return false
        }
        return true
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
