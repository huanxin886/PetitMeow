package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import java.io.File
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.time.ZoneId
import kotlin.math.roundToLong
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import timber.log.Timber

/**
 * 鱼获统计持久化账本引擎：消费 C++ 侧发出的 `fish_session_start` / `fish_catch` / `fish_session_end`
 * 结构化指标，实时更新 [state] 并原子写入 `<storageDir>/ledger.json`。
 */
class FishingStatsStore(
    private val storageDir: File,
    private val clock: () -> Long = System::currentTimeMillis,
    private val zoneId: ZoneId = ZoneId.systemDefault(),
) {
    private val lock = Any()
    private val ledgerFile = File(storageDir, LEDGER_FILE_NAME)
    private val sessionsById = LinkedHashMap<String, FishingSessionRecord>()
    private val suppressedSessionIds = mutableSetOf<String>()
    private var activeFallbackSessionId: String? = null

    private val _state = MutableStateFlow(FishingLedgerSnapshot.EMPTY)
    val state: StateFlow<FishingLedgerSnapshot> = _state.asStateFlow()

    init {
        reload()
    }

    fun snapshot(): FishingLedgerSnapshot = synchronized(lock) { _state.value }

    /** 从 `<storageDir>/ledger.json` 重新加载；主文件损坏或缺失时自动回退 `.bak` 备份，仍失败才降级为空账本。 */
    fun reload() {
        synchronized(lock) {
            sessionsById.clear()
            activeFallbackSessionId = null
            val bakFile = File(storageDir, "$LEDGER_FILE_NAME.bak")
            val parsed = readLedgerFileOrNull(ledgerFile) ?: readLedgerFileOrNull(bakFile)
            if (parsed != null && parsed.schemaVersion > 0) {
                for (session in parsed.sessions) {
                    if (session.sessionId.isBlank() || session.dayKey.isBlank()) continue
                    sessionsById[session.sessionId] = FishingStatsAggregator.sanitizeSession(session)
                }
                pruneRetentionLocked()
            }
            publishLocked()
        }
    }

    private fun readLedgerFileOrNull(file: File): FishingLedgerFile? {
        if (!file.exists()) return null
        return runCatching {
            val raw = file.readText(Charsets.UTF_8)
            if (raw.isBlank()) null else FishingStatsJson.decodeFromString<FishingLedgerFile>(raw)
        }.onFailure { err ->
            Timber.w(err, "Failed to read fishing stats ledger %s", file.absolutePath)
        }.getOrNull()
    }

    /** 清空全部统计记录并原子覆盖落盘；若落盘失败立即回滚内存状态，保证界面与磁盘一致。 */
    fun clearAll(): Boolean {
        synchronized(lock) {
            val prevSessions = LinkedHashMap(sessionsById)
            val prevSuppressed = HashSet(suppressedSessionIds)
            val prevFallback = activeFallbackSessionId
            for ((sid, rec) in sessionsById) {
                if (rec.status == FishingSessionRecord.STATUS_RUNNING) {
                    suppressedSessionIds.add(sid)
                }
            }
            sessionsById.clear()
            activeFallbackSessionId = null
            if (!persistLocked(nowMs = clock())) {
                sessionsById.clear()
                sessionsById.putAll(prevSessions)
                suppressedSessionIds.clear()
                suppressedSessionIds.addAll(prevSuppressed)
                activeFallbackSessionId = prevFallback
                publishLocked()
                return false
            }
            publishLocked()
            return true
        }
    }

    /** 删除指定游戏日（`YYYY-MM-DD`）的全部场次并原子落盘；若落盘失败立即回滚内存状态。 */
    fun deleteDay(dayKey: String): Boolean {
        val target = dayKey.trim()
        if (target.isEmpty()) return false
        synchronized(lock) {
            val toRemove = sessionsById.values.filter { it.dayKey == target }
            if (toRemove.isEmpty()) return false
            val prevSessions = LinkedHashMap(sessionsById)
            val prevSuppressed = HashSet(suppressedSessionIds)
            val prevFallback = activeFallbackSessionId
            for (rec in toRemove) {
                if (rec.status == FishingSessionRecord.STATUS_RUNNING) {
                    suppressedSessionIds.add(rec.sessionId)
                }
                sessionsById.remove(rec.sessionId)
            }
            if (activeFallbackSessionId != null && activeFallbackSessionId !in sessionsById) {
                activeFallbackSessionId = null
            }
            if (!persistLocked(nowMs = clock())) {
                sessionsById.clear()
                sessionsById.putAll(prevSessions)
                suppressedSessionIds.clear()
                suppressedSessionIds.addAll(prevSuppressed)
                activeFallbackSessionId = prevFallback
                publishLocked()
                return false
            }
            publishLocked()
            return true
        }
    }

    /** 消费一条 `@@PETIT:METRIC@@` 载荷；非鱼获阶段直接忽略。 */
    fun onMetric(payload: ParsedMetricPayload) {
        val phase = payload.phase ?: return
        if (phase !in FISHING_METRIC_PHASES) return
        synchronized(lock) {
            val nowMs = clock()
            when (phase) {
                PHASE_SESSION_START -> handleSessionStartLocked(payload, nowMs)
                PHASE_CATCH -> handleCatchLocked(payload, nowMs)
                PHASE_SESSION_END -> handleSessionEndLocked(payload, nowMs)
            }
            pruneRetentionLocked()
            publishLocked()
            persistLocked(nowMs)
        }
    }

    private fun handleSessionStartLocked(payload: ParsedMetricPayload, nowMs: Long) {
        val mode = resolveMode(payload)
        val rawSid = payload.extras["session_id"]?.trim().orEmpty()
        val sessionId = rawSid.ifEmpty { "${mode.wire}_$nowMs".also { activeFallbackSessionId = it } }
        if (rawSid.isNotEmpty()) {
            activeFallbackSessionId = null
        }
        suppressedSessionIds.remove(sessionId)

        // 单进程同时只执行一个钓鱼任务；若上一场未收到 end 仍停留在 running，自动封口为 interrupted
        for ((id, rec) in sessionsById.entries.toList()) {
            if (id != sessionId && rec.status == FishingSessionRecord.STATUS_RUNNING) {
                sessionsById[id] = rec.copy(
                    status = FishingSessionRecord.STATUS_INTERRUPTED,
                    endedAtMs = rec.endedAtMs ?: nowMs,
                    updatedAtMs = nowMs,
                )
            }
        }

        val existing = sessionsById[sessionId]
        if (existing != null) {
            sessionsById[sessionId] = existing.copy(
                mode = mode.wire,
                status = FishingSessionRecord.STATUS_RUNNING,
                updatedAtMs = nowMs,
            )
            return
        }

        sessionsById[sessionId] = FishingSessionRecord(
            sessionId = sessionId,
            dayKey = serverGameDayKey(nowMs, zoneId),
            mode = mode.wire,
            startedAtMs = nowMs,
            updatedAtMs = nowMs,
            endedAtMs = null,
            durationSecs = 0L,
            status = FishingSessionRecord.STATUS_RUNNING,
        )
    }

    private fun handleCatchLocked(payload: ParsedMetricPayload, nowMs: Long) {
        val mode = resolveMode(payload)
        val durationFromPayload = counterDurationSecs(payload)
        val sessionId = resolveSessionIdLocked(payload, mode, nowMs)
        if (sessionId in suppressedSessionIds) return
        val existing = sessionsById[sessionId] ?: run {
            val estimatedStart = if (durationFromPayload != null && durationFromPayload > 0L) {
                (nowMs - durationFromPayload * 1000L).coerceAtLeast(0L)
            } else {
                nowMs
            }
            FishingSessionRecord(
                sessionId = sessionId,
                dayKey = serverGameDayKey(estimatedStart, zoneId),
                mode = mode.wire,
                startedAtMs = estimatedStart,
                updatedAtMs = nowMs,
                status = FishingSessionRecord.STATUS_RUNNING,
            )
        }

        val rawFishName = payload.extras["fish_name"]
        val canonicalName = FishRarityCatalog.canonicalDisplayName(rawFishName)
        val isNamed = canonicalName.isNotEmpty()
        val isRadiant = parseBoolFlag(payload, "is_radiant")
        val isNew = parseBoolFlag(payload, "is_new")
        val isGoldShadow = parseBoolFlag(payload, "is_gold_shadow")
        val toastRarity = payload.extras["toast_rarity"]
        val resolvedRarity = FishRarityCatalog.resolveRarity(
            name = if (isNamed) canonicalName else null,
            observedHint = toastRarity,
        )

        val nextFishCounts = LinkedHashMap(existing.fishCounts)
        val nextRadiantFish = LinkedHashMap(existing.radiantFishCounts)
        val nextHints = LinkedHashMap(existing.fishRarityHints)

        if (isNamed) {
            nextFishCounts[canonicalName] = (nextFishCounts[canonicalName] ?: 0) + 1
            if (isRadiant) {
                nextRadiantFish[canonicalName] = (nextRadiantFish[canonicalName] ?: 0) + 1
            }
            if (resolvedRarity != FishRarity.UNKNOWN) {
                val prev = nextHints[canonicalName]?.let(FishRarity::fromWire)
                if (prev == null || resolvedRarity.sortRank < prev.sortRank) {
                    nextHints[canonicalName] = resolvedRarity.wire
                }
            }
        }

        val nextCatches = maxOf(existing.catches + 1, counterInt(payload, "catches") ?: 0)
        val nextCasts = maxOf(existing.casts, counterInt(payload, "casts") ?: 0)
        val nextRed = maxOf(existing.redEvents, counterInt(payload, "red_events") ?: 0)
        val nextEats = maxOf(existing.eats, counterInt(payload, "eats") ?: 0)
        val nextEscaped = maxOf(existing.escaped, counterInt(payload, "escaped") ?: 0)
        val nextTimeouts = maxOf(existing.timeouts, counterInt(payload, "timeouts") ?: 0)

        val nextGoldRarity = existing.goldRarityCatches + if (resolvedRarity == FishRarity.GOLD) 1 else 0
        val nextPurpleRarity = existing.purpleRarityCatches + if (resolvedRarity == FishRarity.PURPLE) 1 else 0
        val nextNormalRarity = existing.normalRarityCatches + if (resolvedRarity == FishRarity.NORMAL) 1 else 0
        val nextUnknownRarity = existing.unknownRarityCatches + if (resolvedRarity == FishRarity.UNKNOWN) 1 else 0

        val nextGoldShadow = existing.goldShadowCatches + if (isGoldShadow) 1 else 0
        val nextRadiant = maxOf(
            existing.radiantCatches + if (isRadiant) 1 else 0,
            counterInt(payload, "radiant_catches") ?: 0,
        )
        val nextNew = maxOf(
            existing.newCatches + if (isNew) 1 else 0,
            counterInt(payload, "new_catches") ?: 0,
        )
        val elapsedFallback = ((nowMs - existing.startedAtMs) / 1000L).coerceAtLeast(0L)
        val nextDuration = maxOf(existing.durationSecs, durationFromPayload ?: elapsedFallback)

        val updated = existing.copy(
            mode = mode.wire,
            updatedAtMs = nowMs,
            durationSecs = nextDuration,
            casts = nextCasts,
            catches = nextCatches,
            goldRarityCatches = nextGoldRarity,
            purpleRarityCatches = nextPurpleRarity,
            normalRarityCatches = nextNormalRarity,
            unknownRarityCatches = nextUnknownRarity,
            goldShadowCatches = nextGoldShadow,
            radiantCatches = nextRadiant,
            newCatches = nextNew,
            unidentifiedCatches = (nextCatches - nextFishCounts.values.sum()).coerceAtLeast(0),
            eats = nextEats,
            escaped = nextEscaped,
            timeouts = nextTimeouts,
            redEvents = nextRed,
            fishCounts = nextFishCounts,
            radiantFishCounts = nextRadiantFish,
            fishRarityHints = nextHints,
        )
        sessionsById[sessionId] = FishingStatsAggregator.sanitizeSession(updated)
    }

    private fun handleSessionEndLocked(payload: ParsedMetricPayload, nowMs: Long) {
        val mode = resolveMode(payload)
        val durationFromPayload = counterDurationSecs(payload)
        val rawSid = payload.extras["session_id"]?.trim().orEmpty()
        val sessionId = rawSid.ifEmpty {
            activeFallbackSessionId
                ?: sessionsById.values.lastOrNull { it.status == FishingSessionRecord.STATUS_RUNNING }?.sessionId
                ?: "${mode.wire}_$nowMs"
        }
        if (suppressedSessionIds.remove(sessionId)) return

        val existing = sessionsById[sessionId] ?: run {
            val estimatedStart = if (durationFromPayload != null && durationFromPayload > 0L) {
                (nowMs - durationFromPayload * 1000L).coerceAtLeast(0L)
            } else {
                nowMs
            }
            FishingSessionRecord(
                sessionId = sessionId,
                dayKey = serverGameDayKey(estimatedStart, zoneId),
                mode = mode.wire,
                startedAtMs = estimatedStart,
                updatedAtMs = nowMs,
            )
        }

        val finalStatus = normalizeEndStatus(payload.extras["status"])
        val rawInterruptReason = (payload.extras["interrupt_reason"] ?: payload.extras["stop_reason"])
            ?.trim()
            ?.takeIf(String::isNotEmpty)
        val finalInterruptReason = if (finalStatus == FishingSessionRecord.STATUS_INTERRUPTED) {
            rawInterruptReason ?: existing.interruptReason
        } else {
            null
        }
        val finalCasts = maxOf(existing.casts, counterInt(payload, "casts") ?: 0)
        val finalCatches = maxOf(existing.catches, counterInt(payload, "catches") ?: 0)
        val finalRadiant = maxOf(existing.radiantCatches, counterInt(payload, "radiant_catches") ?: 0)
        val finalNew = maxOf(existing.newCatches, counterInt(payload, "new_catches") ?: 0)
        val finalRed = maxOf(existing.redEvents, counterInt(payload, "red_events") ?: 0)
        val finalEats = maxOf(existing.eats, counterInt(payload, "eats") ?: 0)
        val finalEscaped = maxOf(existing.escaped, counterInt(payload, "escaped") ?: 0)
        val finalTimeouts = maxOf(existing.timeouts, counterInt(payload, "timeouts") ?: 0)
        val elapsedFallback = ((nowMs - existing.startedAtMs) / 1000L).coerceAtLeast(0L)
        val finalDuration = maxOf(existing.durationSecs, durationFromPayload ?: elapsedFallback)

        val updated = existing.copy(
            mode = mode.wire,
            updatedAtMs = nowMs,
            endedAtMs = nowMs,
            durationSecs = finalDuration,
            status = finalStatus,
            interruptReason = finalInterruptReason,
            casts = finalCasts,
            catches = finalCatches,
            radiantCatches = finalRadiant,
            newCatches = finalNew,
            unidentifiedCatches = (finalCatches - existing.fishCounts.values.sum()).coerceAtLeast(0),
            eats = finalEats,
            escaped = finalEscaped,
            timeouts = finalTimeouts,
            redEvents = finalRed,
        )
        sessionsById[sessionId] = FishingStatsAggregator.sanitizeSession(updated)
        if (sessionId == activeFallbackSessionId) {
            activeFallbackSessionId = null
        }
    }

    private fun resolveSessionIdLocked(
        payload: ParsedMetricPayload,
        mode: FishingMode,
        nowMs: Long,
    ): String {
        val raw = payload.extras["session_id"]?.trim().orEmpty()
        if (raw.isNotEmpty()) return raw
        activeFallbackSessionId?.let { return it }
        sessionsById.values.lastOrNull { it.status == FishingSessionRecord.STATUS_RUNNING }?.let {
            return it.sessionId
        }
        return "${mode.wire}_$nowMs".also { activeFallbackSessionId = it }
    }

    private fun resolveMode(payload: ParsedMetricPayload): FishingMode {
        val raw = payload.extras["mode"]?.takeIf(String::isNotBlank) ?: payload.task
        return FishingMode.fromWire(raw)
    }

    private fun normalizeEndStatus(raw: String?): String = when (raw?.trim()?.lowercase()) {
        FishingSessionRecord.STATUS_COMPLETED -> FishingSessionRecord.STATUS_COMPLETED
        FishingSessionRecord.STATUS_STOPPED -> FishingSessionRecord.STATUS_STOPPED
        FishingSessionRecord.STATUS_INTERRUPTED -> FishingSessionRecord.STATUS_INTERRUPTED
        else -> FishingSessionRecord.STATUS_COMPLETED
    }

    private fun pruneRetentionLocked() {
        if (sessionsById.isEmpty()) return
        val byDay = sessionsById.values.groupBy { it.dayKey }
        val keptDayKeys = byDay.keys.sorted().takeLast(MAX_DAYS).toHashSet()
        val retained = ArrayList<FishingSessionRecord>(sessionsById.size)
        for ((dayKey, dayList) in byDay) {
            if (dayKey !in keptDayKeys) continue
            val sorted = dayList.sortedWith(
                compareBy<FishingSessionRecord> { it.startedAtMs }.thenBy { it.updatedAtMs },
            )
            val sliced = if (sorted.size > MAX_SESSIONS_PER_DAY) {
                sorted.takeLast(MAX_SESSIONS_PER_DAY)
            } else {
                sorted
            }
            retained.addAll(sliced)
        }
        if (retained.size != sessionsById.size) {
            sessionsById.clear()
            for (rec in retained) {
                sessionsById[rec.sessionId] = rec
            }
        }
    }

    private fun publishLocked() {
        _state.value = FishingStatsAggregator.aggregateSessions(sessionsById.values.toList())
    }

    private fun persistLocked(nowMs: Long): Boolean {
        val fileModel = FishingLedgerFile(
            schemaVersion = FISHING_STATS_SCHEMA_VERSION,
            updatedAtMs = nowMs,
            sessions = sessionsById.values.toList(),
        )
        return runCatching {
            val encoded = FishingStatsJson.encodeToString(FishingLedgerFile.serializer(), fileModel)
            writeAtomically(encoded)
            true
        }.onFailure { err ->
            Timber.w(err, "Failed to persist fishing stats ledger to %s", ledgerFile.absolutePath)
        }.getOrDefault(false)
    }

    private fun writeAtomically(content: String) {
        if (!storageDir.exists()) {
            storageDir.mkdirs()
        }
        val tmpFile = File(storageDir, "$LEDGER_FILE_NAME.tmp")
        tmpFile.writeText(content, Charsets.UTF_8)
        try {
            Files.move(
                tmpFile.toPath(),
                ledgerFile.toPath(),
                StandardCopyOption.REPLACE_EXISTING,
                StandardCopyOption.ATOMIC_MOVE,
            )
        } catch (_: AtomicMoveNotSupportedException) {
            // 部分 Android FUSE/SDCardFS 分区不支持跨节点 ATOMIC_MOVE，回退为普通原子覆盖移动
            Files.move(
                tmpFile.toPath(),
                ledgerFile.toPath(),
                StandardCopyOption.REPLACE_EXISTING,
            )
        } catch (_: Throwable) {
            // 安全兜底：仅当现有主账本有效可读时才更新 .bak（绝不用损坏主文件覆写有效 .bak），
            // 写完并解码校验通过后再清理 .bak；任意失败均无条件回滚 .bak。
            val bakFile = File(storageDir, "$LEDGER_FILE_NAME.bak")
            val hadValidExisting = ledgerFile.exists() && readLedgerFileOrNull(ledgerFile) != null
            if (hadValidExisting) {
                ledgerFile.copyTo(bakFile, overwrite = true)
            }
            try {
                if (!tmpFile.renameTo(ledgerFile)) {
                    ledgerFile.writeText(content, Charsets.UTF_8)
                    tmpFile.delete()
                }
                check(readLedgerFileOrNull(ledgerFile) != null) { "Written ledger verification failed" }
                bakFile.delete()
            } catch (writeErr: Throwable) {
                if (bakFile.exists()) {
                    runCatching { bakFile.copyTo(ledgerFile, overwrite = true) }
                }
                throw writeErr
            }
        }
    }

    private fun counterInt(payload: ParsedMetricPayload, key: String): Int? =
        payload.counters[key]?.takeIf(Double::isFinite)?.roundToLong()?.toInt()?.coerceAtLeast(0)

    private fun counterDurationSecs(payload: ParsedMetricPayload): Long? =
        payload.counters["duration_s"]?.takeIf(Double::isFinite)?.roundToLong()?.coerceAtLeast(0L)

    private fun parseBoolFlag(payload: ParsedMetricPayload, key: String): Boolean {
        val raw = payload.extras[key]?.trim()?.lowercase()
        if (raw != null) {
            return raw == "true" || raw == "1" || raw == "yes"
        }
        val num = payload.counters[key]
        if (num != null && num.isFinite()) {
            return num >= 0.5
        }
        return false
    }

    companion object {
        const val PHASE_SESSION_START = "fish_session_start"
        const val PHASE_CATCH = "fish_catch"
        const val PHASE_SESSION_END = "fish_session_end"
        const val LEDGER_FILE_NAME = "ledger.json"
        const val MAX_DAYS = 400
        const val MAX_SESSIONS_PER_DAY = 200

        val FISHING_METRIC_PHASES: Set<String> = setOf(
            PHASE_SESSION_START,
            PHASE_CATCH,
            PHASE_SESSION_END,
        )
    }
}

/**
 * 进程级鱼获统计总线，对接 [com.aliothmoon.maafw.runner.LiveRunMetricsBus] 与统计页 UI。
 * 在 [initialize] 完成前收到的鱼获指标会暂存在内存队列中，待初始化完毕后按序重放。
 */
object FishingStatsBus {
    private const val MAX_PENDING_BEFORE_INIT = 256

    private val lock = Any()
    private var store: FishingStatsStore? = null
    private val pendingBeforeInit = ArrayList<ParsedMetricPayload>()

    private val _state = MutableStateFlow(FishingLedgerSnapshot.EMPTY)
    val state: StateFlow<FishingLedgerSnapshot> = _state.asStateFlow()

    fun initialize(
        storageDir: File,
        clock: () -> Long = System::currentTimeMillis,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): FishingStatsStore {
        val created = FishingStatsStore(storageDir = storageDir, clock = clock, zoneId = zoneId)
        synchronized(lock) {
            store = created
            if (pendingBeforeInit.isNotEmpty()) {
                for (payload in pendingBeforeInit) {
                    created.onMetric(payload)
                }
                pendingBeforeInit.clear()
            }
            _state.value = created.state.value
        }
        return created
    }

    fun onMetric(payload: ParsedMetricPayload) {
        if (payload.phase !in FishingStatsStore.FISHING_METRIC_PHASES) return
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
                Timber.w(err, "FishingStatsBus.onMetric failed for phase=%s", payload.phase)
            }
        }
    }

    fun reload() {
        synchronized(lock) {
            val active = store ?: return
            active.reload()
            _state.value = active.state.value
        }
    }

    fun clearAll(): Boolean {
        synchronized(lock) {
            val active = store ?: return false
            val ok = active.clearAll()
            _state.value = active.state.value
            return ok
        }
    }

    fun deleteDay(dayKey: String): Boolean {
        synchronized(lock) {
            val active = store ?: return false
            val ok = active.deleteDay(dayKey)
            _state.value = active.state.value
            return ok
        }
    }

    fun currentStore(): FishingStatsStore? = synchronized(lock) { store }

    internal fun resetForTest() {
        synchronized(lock) {
            store = null
            pendingBeforeInit.clear()
            _state.value = FishingLedgerSnapshot.EMPTY
        }
    }
}
