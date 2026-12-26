package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import java.time.Instant
import java.time.ZoneId
import kotlin.math.roundToLong
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.asStateFlow
import timber.log.Timber

/**
 * 常驻收获统计持久化账本（支持钓鱼 / 赶海 / 捕虫分报告 + 未识别拾取原文留存）。
 * 依托 M0 [GuardedJsonStore] 原子写入 `<storageDir>/harvest_ledger.json`，主坏回退 `.bak`、双损坏留证隔离。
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

    private val guard = GuardedJsonStore(
        storeName = "HarvestStatsStore",
        fileProvider = { ledgerFile },
        decoder = ::decodeValidLedger,
        encoder = { payload -> HarvestStatsJson.encodeToString(HarvestLedgerFile.serializer(), payload) },
        clock = clock,
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    val lastStorageError: StateFlow<StorageErrorInfo?> = guard.lastStorageError
    val isPersistBlocked: Boolean get() = guard.isPersistBlocked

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
            val parsed = guard.load(nowMs = clock())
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
            // 赶海贝壳/珊瑚枝归入赶海拾取分项计数，严禁污染「未识别 OCR 原文」列表。
            if (kindHint == null || kindHint == HarvestKind.SHORE) {
                val collectible = HarvestCatalog.classifyShoreCollectible(trimmed)
                if (collectible != null) {
                    return recordShoreCollectibleLocked(
                        collectibleType = collectible,
                        sessionId = sessionId,
                        timestampMs = timestampMs,
                        runId = runId,
                        pendingAtUs = pendingAtUs,
                        emitted = emitted,
                    )
                }
            }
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
        val rawSid = resolveTargetSessionIdLocked(
            kindWire = sp.kind,
            explicitSessionId = sessionId,
            dayKey = dayKey,
        )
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

        val radiantHourly = IntArray(24) { idx -> prev?.radiantHourlyCounts?.getOrNull(idx) ?: 0 }
        if (isRadiant) {
            radiantHourly[hour] = (radiantHourly[hour] + 1).coerceAtMost(hourly[hour])
        }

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
            radiantHourlyCounts = radiantHourly.toList(),
            durationSecs = prev?.durationSecs ?: 0L,
            navMode = prev?.navMode,
            tongsCaught = prev?.tongsCaught ?: 0,
            shellsPicked = prev?.shellsPicked ?: 0,
            coralsPicked = prev?.coralsPicked ?: 0,
            snowballsBlocked = prev?.snowballsBlocked ?: 0,
            shoalsSwept = prev?.shoalsSwept ?: 0,
            cyclesCompleted = prev?.cyclesCompleted ?: 0,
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

        val nextRadiantHourly = IntArray(24) { idx -> candidate.radiantHourlyCounts.getOrNull(idx) ?: 0 }
        if (addRadiant) {
            val eventHour = Instant.ofEpochMilli(timestampMs).atZone(zoneId).hour.coerceIn(0, 23)
            val hourCap = (candidate.hourlyCounts.getOrNull(eventHour) ?: 0).coerceAtLeast(0)
            if (nextRadiantHourly[eventHour] < hourCap) {
                nextRadiantHourly[eventHour] += 1
            } else {
                // 若补录事件跨过整点，落到同场仍有剩余普通配额的最近小时桶，保持总量与分桶一致
                val fallbackHour = (0 until 24).lastOrNull { h ->
                    nextRadiantHourly[h] < (candidate.hourlyCounts.getOrNull(h) ?: 0)
                }
                if (fallbackHour != null) {
                    nextRadiantHourly[fallbackHour] += 1
                }
            }
        }

        val nextRev = nextRevisionLocked(candidate.sessionId, candidate.revision)
        val upgraded = candidate.copy(
            updatedAtMs = maxOf(candidate.updatedAtMs, timestampMs),
            revision = nextRev,
            radiantCount = nextRadiantTotal,
            newCount = nextNewTotal,
            radiantSpeciesCounts = nextRadiantMap,
            radiantHourlyCounts = nextRadiantHourly.toList(),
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
                PHASE_HARVEST_SESSION_START -> {
                    handleSessionStartLocked(
                        payload = payload,
                        nowMs = nowMs,
                        pendingAtUs = atUs,
                        emitted = emitted,
                    )
                }
                PHASE_HARVEST_SESSION_PROGRESS -> {
                    handleSessionProgressLocked(
                        payload = payload,
                        nowMs = nowMs,
                        pendingAtUs = atUs,
                    )
                }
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
                        val itemTypeHint = payload.extras["item_type"]?.trim()?.lowercase()
                        val runId = payload.extras["run_id"]?.trim()?.takeIf { it.isNotEmpty() }
                        val collectible = if (kindHint == null || kindHint == HarvestKind.SHORE) {
                            HarvestCatalog.classifyShoreCollectible(raw, itemTypeHint)
                        } else {
                            null
                        }
                        if (collectible != null) {
                            recordShoreCollectibleLocked(
                                collectibleType = collectible,
                                sessionId = sid,
                                timestampMs = nowMs,
                                runId = runId,
                                pendingAtUs = atUs,
                                emitted = emitted,
                            )
                        } else {
                            val rarity = payload.extras["rarity"]
                            val isRadiant = payload.extras["is_radiant"] == "true" || payload.extras["radiant"] == "1"
                            val isNew = payload.extras["is_new"] == "true" || payload.extras["new"] == "1"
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
                }
                PHASE_HARVEST_SESSION_END -> {
                    handleSessionEndLocked(
                        payload = payload,
                        nowMs = nowMs,
                        pendingAtUs = atUs,
                        emitted = emitted,
                    )
                }
            }
        }
        for (ev in emitted) {
            _commitEvents.tryEmit(ev)
        }
    }

    private fun resolveTargetSessionIdLocked(
        kindWire: String,
        explicitSessionId: String?,
        dayKey: String,
    ): String {
        val clean = explicitSessionId?.trim()?.takeIf { it.isNotEmpty() && it != LEGACY_COASTAL_PICKUP_SID }
        if (clean != null) return clean
        val activeRunning = sessionsById.values
            .filter {
                it.kind == kindWire &&
                    it.dayKey == dayKey &&
                    it.status == FishingSessionRecord.STATUS_RUNNING
            }
            .maxByOrNull { it.updatedAtMs }
        if (activeRunning != null) return activeRunning.sessionId
        return "harvest_${kindWire}_$dayKey"
    }

    private fun recordShoreCollectibleLocked(
        collectibleType: String,
        sessionId: String?,
        timestampMs: Long,
        runId: String?,
        pendingAtUs: Long?,
        emitted: MutableList<HarvestSessionCommitEvent>,
    ): Boolean {
        val dayKey = serverGameDayKey(timestampMs, zoneId)
        val targetSid = resolveTargetSessionIdLocked(
            kindWire = HarvestKind.SHORE.wire,
            explicitSessionId = sessionId,
            dayKey = dayKey,
        )
        val prev = sessionsById[targetSid]
        val prevAtUs = lastAcceptedAtUs
        val nextRev = nextRevisionLocked(targetSid, prev?.revision ?: 0L)
        val addShell = if (collectibleType == HarvestCatalog.COLLECTIBLE_SHELL) 1 else 0
        val addCoral = if (collectibleType == HarvestCatalog.COLLECTIBLE_CORAL) 1 else 0
        val updated = if (prev != null) {
            prev.copy(
                updatedAtMs = maxOf(prev.updatedAtMs, timestampMs),
                revision = nextRev,
                runId = runId?.takeIf { it.isNotBlank() } ?: prev.runId,
                shellsPicked = prev.shellsPicked + addShell,
                coralsPicked = prev.coralsPicked + addCoral,
            )
        } else {
            HarvestSessionRecord(
                sessionId = targetSid,
                dayKey = dayKey,
                kind = HarvestKind.SHORE.wire,
                startedAtMs = timestampMs,
                updatedAtMs = timestampMs,
                status = FishingSessionRecord.STATUS_RUNNING,
                revision = nextRev,
                runId = runId?.takeIf { it.isNotBlank() },
                shellsPicked = addShell,
                coralsPicked = addCoral,
            )
        }
        sessionsById[targetSid] = updated
        if (pendingAtUs != null && pendingAtUs > lastAcceptedAtUs) {
            lastAcceptedAtUs = pendingAtUs
        }
        if (!persistLocked(timestampMs)) {
            _persistFailureCount += 1
            if (prev != null) sessionsById[targetSid] = prev else sessionsById.remove(targetSid)
            lastAcceptedAtUs = prevAtUs
            return false
        }
        revisionFloorBySession[targetSid] = updated.revision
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
                catches = updated.totalYieldCount,
                occurredAtMs = timestampMs,
            ),
        )
        return true
    }

    private fun handleSessionStartLocked(
        payload: ParsedMetricPayload,
        nowMs: Long,
        pendingAtUs: Long?,
        emitted: MutableList<HarvestSessionCommitEvent>,
    ) {
        val kind = HarvestKind.fromWire(payload.extras["kind"]) ?: HarvestKind.SHORE
        val sid = payload.extras["session_id"]?.trim()?.takeIf { it.isNotEmpty() } ?: return
        val dayKey = serverGameDayKey(nowMs, zoneId)
        val navMode = payload.extras["nav_mode"]?.trim()?.takeIf { it.isNotEmpty() }
        val runId = payload.extras["run_id"]?.trim()?.takeIf { it.isNotEmpty() }

        val prevSnapshot = LinkedHashMap(sessionsById)
        val prevAtUs = lastAcceptedAtUs

        // 封口同分类残留的旧 running 场次，保证同一时刻仅有一场活跃
        for ((oldId, oldRec) in sessionsById.entries.toList()) {
            if (oldId != sid && oldRec.harvestKind == kind && oldRec.status == FishingSessionRecord.STATUS_RUNNING) {
                val closedRev = nextRevisionLocked(oldId, oldRec.revision)
                sessionsById[oldId] = oldRec.copy(
                    status = FishingSessionRecord.STATUS_STOPPED,
                    endedAtMs = oldRec.endedAtMs ?: nowMs,
                    updatedAtMs = maxOf(oldRec.updatedAtMs, nowMs),
                    durationSecs = maxOf(oldRec.durationSecs, ((nowMs - oldRec.startedAtMs) / 1000L).coerceAtLeast(0L)),
                    revision = closedRev,
                )
            }
        }

        val existing = sessionsById[sid]
        val nextRev = nextRevisionLocked(sid, existing?.revision ?: 0L)
        val started = if (existing != null) {
            existing.copy(
                updatedAtMs = maxOf(existing.updatedAtMs, nowMs),
                status = FishingSessionRecord.STATUS_RUNNING,
                navMode = navMode ?: existing.navMode,
                runId = runId ?: existing.runId,
                revision = nextRev,
            )
        } else {
            HarvestSessionRecord(
                sessionId = sid,
                dayKey = dayKey,
                kind = kind.wire,
                startedAtMs = nowMs,
                updatedAtMs = nowMs,
                status = FishingSessionRecord.STATUS_RUNNING,
                revision = nextRev,
                runId = runId,
                navMode = navMode,
            )
        }
        sessionsById[sid] = started
        if (pendingAtUs != null && pendingAtUs > lastAcceptedAtUs) {
            lastAcceptedAtUs = pendingAtUs
        }
        if (!persistLocked(nowMs)) {
            _persistFailureCount += 1
            sessionsById.clear()
            sessionsById.putAll(prevSnapshot)
            lastAcceptedAtUs = prevAtUs
            return
        }
        revisionFloorBySession[sid] = started.revision
        publishLocked(nowMs)
        emitted.add(
            HarvestSessionCommitEvent(
                runId = started.runId,
                dayKey = started.dayKey,
                sessionId = started.sessionId,
                revision = started.revision,
                scene = started.kind,
                reason = "start",
                status = started.status,
                catches = started.totalYieldCount,
                occurredAtMs = nowMs,
            ),
        )
    }

    private fun handleSessionProgressLocked(
        payload: ParsedMetricPayload,
        nowMs: Long,
        pendingAtUs: Long?,
    ) {
        val kind = HarvestKind.fromWire(payload.extras["kind"]) ?: HarvestKind.SHORE
        val sid = payload.extras["session_id"]?.trim()?.takeIf { it.isNotEmpty() } ?: return
        val prev = sessionsById[sid] ?: HarvestSessionRecord(
            sessionId = sid,
            dayKey = serverGameDayKey(nowMs, zoneId),
            kind = kind.wire,
            startedAtMs = nowMs,
            updatedAtMs = nowMs,
            status = FishingSessionRecord.STATUS_RUNNING,
            navMode = payload.extras["nav_mode"]?.trim()?.takeIf { it.isNotEmpty() },
            runId = payload.extras["run_id"]?.trim()?.takeIf { it.isNotEmpty() },
        )
        val merged = mergeSessionCounters(prev, payload, nowMs, endStatus = null)
        val prevAtUs = lastAcceptedAtUs
        val hadPrev = sessionsById.containsKey(sid)
        sessionsById[sid] = merged
        if (pendingAtUs != null && pendingAtUs > lastAcceptedAtUs) {
            lastAcceptedAtUs = pendingAtUs
        }
        if (!persistLocked(nowMs)) {
            _persistFailureCount += 1
            if (hadPrev) sessionsById[sid] = prev else sessionsById.remove(sid)
            lastAcceptedAtUs = prevAtUs
            return
        }
        revisionFloorBySession[sid] = merged.revision
        publishLocked(nowMs)
    }

    private fun handleSessionEndLocked(
        payload: ParsedMetricPayload,
        nowMs: Long,
        pendingAtUs: Long?,
        emitted: MutableList<HarvestSessionCommitEvent>,
    ) {
        val sid = payload.extras["session_id"]?.trim()?.takeIf { it.isNotEmpty() } ?: return
        val endStatus = payload.extras["status"]?.trim()?.takeIf { it.isNotEmpty() }
            ?: FishingSessionRecord.STATUS_COMPLETED
        val kind = HarvestKind.fromWire(payload.extras["kind"]) ?: HarvestKind.SHORE
        val existing = sessionsById[sid]
        val base = existing ?: run {
            val hasPayloadCounters = payload.counters.containsKey("duration_s") ||
                payload.counters.containsKey("tongs_caught") ||
                payload.counters.containsKey("shells_picked") ||
                payload.counters.containsKey("corals_picked")
            if (!hasPayloadCounters) return
            HarvestSessionRecord(
                sessionId = sid,
                dayKey = serverGameDayKey(nowMs, zoneId),
                kind = kind.wire,
                startedAtMs = nowMs,
                updatedAtMs = nowMs,
                status = endStatus,
                navMode = payload.extras["nav_mode"]?.trim()?.takeIf { it.isNotEmpty() },
                runId = payload.extras["run_id"]?.trim()?.takeIf { it.isNotEmpty() },
            )
        }
        val ended = mergeSessionCounters(base, payload, nowMs, endStatus = endStatus)
        val prevAtUs = lastAcceptedAtUs
        sessionsById[sid] = ended
        if (pendingAtUs != null && pendingAtUs > lastAcceptedAtUs) {
            lastAcceptedAtUs = pendingAtUs
        }
        if (!persistLocked(nowMs)) {
            _persistFailureCount += 1
            if (existing != null) sessionsById[sid] = existing else sessionsById.remove(sid)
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
                catches = ended.totalYieldCount,
                occurredAtMs = nowMs,
            ),
        )
    }

    private fun mergeSessionCounters(
        base: HarvestSessionRecord,
        payload: ParsedMetricPayload,
        nowMs: Long,
        endStatus: String?,
    ): HarvestSessionRecord {
        fun counterInt(key: String): Int? =
            payload.counters[key]?.takeIf(Double::isFinite)?.roundToLong()?.toInt()?.coerceAtLeast(0)
                ?: payload.extras[key]?.toIntOrNull()?.coerceAtLeast(0)

        fun counterLong(key: String): Long? =
            payload.counters[key]?.takeIf(Double::isFinite)?.roundToLong()?.coerceAtLeast(0L)
                ?: payload.extras[key]?.toDoubleOrNull()?.takeIf(Double::isFinite)?.roundToLong()?.coerceAtLeast(0L)

        val nextRev = nextRevisionLocked(base.sessionId, base.revision)
        val navMode = payload.extras["nav_mode"]?.trim()?.takeIf { it.isNotEmpty() } ?: base.navMode
        val runId = payload.extras["run_id"]?.trim()?.takeIf { it.isNotEmpty() } ?: base.runId
        val reportedDuration = counterLong("duration_s")
        val elapsedFallback = ((nowMs - base.startedAtMs) / 1000L).coerceAtLeast(0L)
        val nextDuration = maxOf(base.durationSecs, reportedDuration ?: elapsedFallback)
        return base.copy(
            updatedAtMs = maxOf(base.updatedAtMs, nowMs),
            endedAtMs = if (endStatus != null) nowMs else base.endedAtMs,
            status = endStatus ?: base.status,
            revision = nextRev,
            runId = runId,
            navMode = navMode,
            durationSecs = nextDuration,
            tongsCaught = maxOf(base.tongsCaught, counterInt("tongs_caught") ?: 0),
            shellsPicked = maxOf(base.shellsPicked, counterInt("shells_picked") ?: 0),
            coralsPicked = maxOf(base.coralsPicked, counterInt("corals_picked") ?: 0),
            snowballsBlocked = maxOf(base.snowballsBlocked, counterInt("snowballs_blocked") ?: 0),
            shoalsSwept = maxOf(base.shoalsSwept, counterInt("shoals_swept") ?: 0),
            cyclesCompleted = maxOf(base.cyclesCompleted, counterInt("cycles_completed") ?: 0),
        )
    }

    private fun extractAtUs(payload: ParsedMetricPayload): Long? {
        val fromCounter = payload.counters["at_us"] ?: payload.counters["at"]
        if (fromCounter != null && fromCounter.isFinite() && fromCounter > 0.0) {
            return fromCounter.toLong()
        }
        return payload.extras["at_us"]?.toLongOrNull() ?: payload.extras["at"]?.toLongOrNull()
    }

    fun clearAll(): Boolean = synchronized(lock) {
        val prevSessions = LinkedHashMap(sessionsById)
        val prevUnrec = LinkedHashMap(unrecognizedByRaw)
        val prevAtUs = lastAcceptedAtUs
        sessionsById.clear()
        unrecognizedByRaw.clear()
        lastAcceptedAtUs = 0L
        val nowMs = clock()
        val ok = guard.clearAndUnblock(buildLedgerPayloadLocked(nowMs), nowMs = nowMs)
        if (!ok) {
            sessionsById.putAll(prevSessions)
            unrecognizedByRaw.putAll(prevUnrec)
            lastAcceptedAtUs = prevAtUs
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

    private fun buildLedgerPayloadLocked(nowMs: Long): HarvestLedgerFile = HarvestLedgerFile(
        schemaVersion = HARVEST_STATS_SCHEMA_VERSION,
        updatedAtMs = nowMs,
        lastAcceptedAtUs = lastAcceptedAtUs,
        sessions = sessionsById.values.sortedByDescending { it.updatedAtMs },
        unrecognized = unrecognizedByRaw.values.sortedByDescending { it.lastSeenAtMs },
    )

    private fun persistLocked(nowMs: Long): Boolean =
        guard.save(buildLedgerPayloadLocked(nowMs), nowMs = nowMs)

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
        const val PHASE_HARVEST_SESSION_PROGRESS = "harvest_session_progress"
        const val PHASE_HARVEST_ITEM = "harvest_item"
        const val PHASE_HARVEST_SESSION_END = "harvest_session_end"
        const val PHASE_HARVEST_SESSION_RESET = "harvest_session_reset"
        const val EMPTY_SESSION_ID = "empty"
        const val LEGACY_COASTAL_PICKUP_SID = "coastal_pickup"
        const val MODE_UPGRADE = "upgrade"

        val HARVEST_METRIC_PHASES: Set<String> = setOf(
            PHASE_HARVEST_SESSION_START,
            PHASE_HARVEST_SESSION_PROGRESS,
            PHASE_HARVEST_ITEM,
            PHASE_HARVEST_SESSION_END,
            PHASE_HARVEST_SESSION_RESET,
        )
    }
}
