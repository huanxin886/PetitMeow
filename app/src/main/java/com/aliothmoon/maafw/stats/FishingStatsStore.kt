package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicReadResult
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import java.time.LocalDate
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import kotlin.math.roundToLong
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asSharedFlow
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
    private val activeSliceByRawId = LinkedHashMap<String, ActiveSliceState>()
    private val seenCaptureIds = LinkedHashSet<String>()
    private var activeFallbackSessionId: String? = null
    @Volatile
    private var _persistFailureCount: Int = 0

    /** 累计落盘失败次数（供诊断与单元测试观测，只读）。 */
    val persistFailureCount: Int
        get() = _persistFailureCount

    /**
     * 追踪单个 C++ `rawSessionId` 跨 06:00 拆分后的当前活动切片与累计基线。
     *
     * C++ `FishSessionMetricGuard` 在单场钓鱼内持续发送单调累计值；每次跨游戏日封口旧片后
     * 将旧片累计值写入基线，使后续切片严格只记录边界之后的增量，确保全局汇总守恒。
     */
    private data class ActiveSliceState(
        val rawSessionId: String,
        var currentSliceId: String,
        var dayKey: String,
        var sliceIndex: Int = 0,
        var baseCasts: Int = 0,
        var baseCatches: Int = 0,
        var baseRadiant: Int = 0,
        var baseNew: Int = 0,
        var baseRedEvents: Int = 0,
        var baseEats: Int = 0,
        var baseEscaped: Int = 0,
        var baseBiteTimeouts: Int = 0,
        var baseReelTimeouts: Int = 0,
        var baseTimeouts: Int = 0,
        var baseDurationSecs: Long = 0L,
        // 对齐上游 #376：跨 06:00 结单写盘失败时置位，阻止后续事件污染旧切片并等待下次重试补写。
        var rolloverBlocked: Boolean = false,
    )

    /** 仅用于诊断与单测：查询指定会话是否处于跨日切分写盘阻塞态。 */
    internal fun isRolloverBlocked(rawSessionId: String): Boolean = synchronized(lock) {
        activeSliceByRawId[rawSessionId]?.rolloverBlocked == true
    }

    private val _state = MutableStateFlow(FishingLedgerSnapshot.EMPTY)
    val state: StateFlow<FishingLedgerSnapshot> = _state.asStateFlow()

    private val _commitEvents = MutableSharedFlow<HarvestSessionCommitEvent>(extraBufferCapacity = 64)
    val commitEvents: SharedFlow<HarvestSessionCommitEvent> = _commitEvents.asSharedFlow()
    private val revisionFloorBySession = LinkedHashMap<String, Long>()

    private val _lastStorageError = MutableStateFlow<StorageErrorInfo?>(null)
    val lastStorageError: StateFlow<StorageErrorInfo?> = _lastStorageError.asStateFlow()

    /** 主备双损坏后置位，阻断后续自动写盘覆盖原路径；仅用户显式 [clearAll] 或外部修复后 [reload] 解除。 */
    @Volatile
    private var persistBlocked: Boolean = false
    val isPersistBlocked: Boolean get() = persistBlocked

    internal val storageDirectory: File
        get() = storageDir

    init {
        reload()
    }

    fun snapshot(): FishingLedgerSnapshot = synchronized(lock) { _state.value }

    /** 只读查询指定游戏日（默认今日）的渔获六项小结，供通知推送等下游模块消费。 */
    fun queryDaySummary(dayKey: String = serverGameDayKey(clock(), zoneId)): FishingSummarySnapshot =
        synchronized(lock) {
            val target = dayKey.trim()
            if (target.isEmpty()) return FishingSummarySnapshot.EMPTY
            val daySessions = sessionsById.values.filter { it.dayKey == target }
            FishingStatsAggregator.summarizeSessions(daySessions)
        }

    /** 只读查询当前游戏日的渔获六项小结。 */
    fun queryTodaySummary(): FishingSummarySnapshot =
        queryDaySummary(serverGameDayKey(clock(), zoneId))

    /** 只读查询指定游戏日的渔获六项小结与合规估算收益快照。 */
    fun queryDaySummaryWithProfit(
        dayKey: String = serverGameDayKey(clock(), zoneId),
        estimator: FishProfitEstimator,
        options: FishProfitOptions = FishProfitOptions.DEFAULT,
    ): FishingSummaryWithProfit {
        val summary = queryDaySummary(dayKey)
        return FishingSummaryWithProfit(
            summary = summary,
            profit = estimator.estimateSummary(summary, options),
        )
    }

    /** 只读查询当前游戏日的渔获六项小结与合规估算收益快照。 */
    fun queryTodaySummaryWithProfit(
        estimator: FishProfitEstimator,
        options: FishProfitOptions = FishProfitOptions.DEFAULT,
    ): FishingSummaryWithProfit = queryDaySummaryWithProfit(
        dayKey = serverGameDayKey(clock(), zoneId),
        estimator = estimator,
        options = options,
    )

    /** 只读查询与单轮运行时间窗相交的渔获六项小结（自动囊括跨 06:00 切分出的前后切片）。 */
    fun queryRunSummary(
        windowStartMs: Long,
        windowEndMs: Long = clock(),
        toleranceMs: Long = 2_000L,
    ): FishingSummarySnapshot = synchronized(lock) {
        FishingStatsAggregator.summarizeWindow(
            sessions = sessionsById.values.toList(),
            windowStartMs = windowStartMs,
            windowEndMs = windowEndMs,
            toleranceMs = toleranceMs,
        )
    }

    /** 只读查询单轮运行时间窗内的渔获六项小结与合规估算收益快照。 */
    fun queryRunSummaryWithProfit(
        windowStartMs: Long,
        windowEndMs: Long = clock(),
        estimator: FishProfitEstimator,
        options: FishProfitOptions = FishProfitOptions.DEFAULT,
        toleranceMs: Long = 2_000L,
    ): FishingSummaryWithProfit {
        val summary = queryRunSummary(windowStartMs, windowEndMs, toleranceMs)
        return FishingSummaryWithProfit(
            summary = summary,
            profit = estimator.estimateSummary(summary, options),
        )
    }

    /** 只读查询与单轮任务时间窗相交的钓鱼会话列表（按 `parentSessionId` 自动合并跨 06:00 切片）。 */
    fun queryRunSessions(
        windowStartMs: Long,
        windowEndMs: Long = clock(),
        toleranceMs: Long = 2_000L,
    ): List<FishingSessionRecord> = synchronized(lock) {
        FishingStatsAggregator.sessionsInWindow(
            sessions = sessionsById.values.toList(),
            windowStartMs = windowStartMs,
            windowEndMs = windowEndMs,
            toleranceMs = toleranceMs,
        )
    }

    /** 只读查询同一原始 `session_id` 跨日切分出的全部有序切片（按开局时间升序）。 */
    fun querySessionFamily(rawSessionId: String): List<FishingSessionRecord> = synchronized(lock) {
        val target = rawSessionId.trim()
        if (target.isEmpty()) return emptyList()
        sessionsById.values
            .filter { it.sessionId == target || it.parentSessionId == target }
            .sortedWith(compareBy<FishingSessionRecord> { it.startedAtMs }.thenBy { it.updatedAtMs })
    }

    /**
     * 从 `<storageDir>/ledger.json` 重新加载：
     * - 主文件损坏时自动从 `.bak` 恢复；
     * - 主备双损坏时自动重命名 `.corrupt.<timestamp>` 隔离留证并上报结构化错误，严禁静默清空覆写磁盘。
     */
    fun reload() {
        synchronized(lock) {
            sessionsById.clear()
            activeSliceByRawId.clear()
            seenCaptureIds.clear()
            revisionFloorBySession.clear()
            activeFallbackSessionId = null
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
                    Timber.w(read.primaryError, "FishingStatsStore recovered from .bak: %s", read.message)
                    _lastStorageError.value = read.toErrorInfo(nowMs)
                    read.value
                }
                is AtomicReadResult.Corrupted -> {
                    persistBlocked = read.isDualCorruption
                    Timber.e(read.primaryError, "FishingStatsStore corruption [%s] dual=%s: %s", read.errorCode, read.isDualCorruption, read.message)
                    _lastStorageError.value = read.toErrorInfo(nowMs)
                    null
                }
            }
            if (parsed != null) {
                for (session in parsed.sessions) {
                    if (session.sessionId.isBlank() || session.dayKey.isBlank()) continue
                    val sanitized = FishingStatsAggregator.sanitizeSession(session)
                    sessionsById[session.sessionId] = sanitized
                    revisionFloorBySession[session.sessionId] = maxOf(
                        revisionFloorBySession[session.sessionId] ?: 0L,
                        sanitized.revision,
                    )
                }
                pruneRetentionLocked()
            }
            publishLocked()
        }
    }

    private fun decodeValidLedger(raw: String): FishingLedgerFile {
        val parsed = FishingStatsJson.decodeFromString<FishingLedgerFile>(raw)
        require(parsed.schemaVersion > 0) { "Invalid fishing ledger schemaVersion=${parsed.schemaVersion}" }
        return parsed
    }

    private fun isValidLedgerJson(raw: String): Boolean =
        runCatching { decodeValidLedger(raw) }.isSuccess

    /** 清空全部统计记录并原子覆盖落盘；若落盘失败立即回滚内存状态，保证界面与磁盘一致。 */
    fun clearAll(): Boolean {
        synchronized(lock) {
            val prevSessions = LinkedHashMap(sessionsById)
            val prevSuppressed = HashSet(suppressedSessionIds)
            val prevSlices = snapshotActiveSlicesLocked()
            val prevSeenCaptureIds = LinkedHashSet(seenCaptureIds)
            val prevFallback = activeFallbackSessionId
            val prevPersistBlocked = persistBlocked
            for ((sid, rec) in sessionsById) {
                if (rec.status == FishingSessionRecord.STATUS_RUNNING) {
                    suppressedSessionIds.add(sid)
                    rec.parentSessionId?.let(suppressedSessionIds::add)
                }
            }
            for ((rawSid, slice) in activeSliceByRawId) {
                suppressedSessionIds.add(rawSid)
                suppressedSessionIds.add(slice.currentSliceId)
            }
            sessionsById.clear()
            activeSliceByRawId.clear()
            seenCaptureIds.clear()
            activeFallbackSessionId = null
            persistBlocked = false
            if (!persistLocked(nowMs = clock())) {
                sessionsById.clear()
                sessionsById.putAll(prevSessions)
                suppressedSessionIds.clear()
                suppressedSessionIds.addAll(prevSuppressed)
                restoreActiveSlicesLocked(prevSlices)
                seenCaptureIds.clear()
                seenCaptureIds.addAll(prevSeenCaptureIds)
                activeFallbackSessionId = prevFallback
                persistBlocked = prevPersistBlocked
                publishLocked()
                return false
            }
            _lastStorageError.value = null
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
            val prevSlices = snapshotActiveSlicesLocked()
            val prevFallback = activeFallbackSessionId
            val removedIds = HashSet<String>(toRemove.size)
            for (rec in toRemove) {
                removedIds.add(rec.sessionId)
                if (rec.status == FishingSessionRecord.STATUS_RUNNING) {
                    suppressedSessionIds.add(rec.sessionId)
                    rec.parentSessionId?.let(suppressedSessionIds::add)
                }
                sessionsById.remove(rec.sessionId)
            }
            val sliceIt = activeSliceByRawId.entries.iterator()
            while (sliceIt.hasNext()) {
                val (rawSid, slice) = sliceIt.next()
                if (slice.currentSliceId in removedIds || slice.dayKey == target) {
                    suppressedSessionIds.add(rawSid)
                    suppressedSessionIds.add(slice.currentSliceId)
                    sliceIt.remove()
                }
            }
            if (activeFallbackSessionId != null &&
                activeFallbackSessionId !in sessionsById &&
                activeFallbackSessionId !in activeSliceByRawId
            ) {
                activeFallbackSessionId = null
            }
            if (!persistLocked(nowMs = clock())) {
                sessionsById.clear()
                sessionsById.putAll(prevSessions)
                suppressedSessionIds.clear()
                suppressedSessionIds.addAll(prevSuppressed)
                restoreActiveSlicesLocked(prevSlices)
                activeFallbackSessionId = prevFallback
                publishLocked()
                return false
            }
            publishLocked()
            return true
        }
    }

    /** 删除单条场次记录并原子落盘（不影响同日其他场次）；若落盘失败立即回滚内存状态。 */
    fun deleteSession(sessionId: String): Boolean {
        val target = sessionId.trim()
        if (target.isEmpty()) return false
        synchronized(lock) {
            val existing = sessionsById[target] ?: return false
            val prevSessions = LinkedHashMap(sessionsById)
            val prevSuppressed = HashSet(suppressedSessionIds)
            val prevSlices = snapshotActiveSlicesLocked()
            val prevFallback = activeFallbackSessionId
            if (existing.status == FishingSessionRecord.STATUS_RUNNING) {
                suppressedSessionIds.add(existing.sessionId)
                existing.parentSessionId?.let(suppressedSessionIds::add)
            }
            sessionsById.remove(target)
            val sliceIt = activeSliceByRawId.entries.iterator()
            while (sliceIt.hasNext()) {
                val (rawSid, slice) = sliceIt.next()
                if (slice.currentSliceId == target) {
                    suppressedSessionIds.add(rawSid)
                    suppressedSessionIds.add(slice.currentSliceId)
                    sliceIt.remove()
                }
            }
            if (activeFallbackSessionId == target) {
                activeFallbackSessionId = null
            }
            if (!persistLocked(nowMs = clock())) {
                sessionsById.clear()
                sessionsById.putAll(prevSessions)
                suppressedSessionIds.clear()
                suppressedSessionIds.addAll(prevSuppressed)
                restoreActiveSlicesLocked(prevSlices)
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
        val eventsToEmit = ArrayList<HarvestSessionCommitEvent>(2)
        synchronized(lock) {
            val nowMs = clock()
            val runIdHint = payload.extras["run_id"]?.trim()?.takeIf { it.isNotEmpty() }
            var committedSessions = LinkedHashMap(sessionsById)
            var committedSuppressed = HashSet(suppressedSessionIds)
            var committedSlices = snapshotActiveSlicesLocked()
            var committedSeenCaptureIds = LinkedHashSet(seenCaptureIds)
            var committedFallback = activeFallbackSessionId
            val prevRevisions = HashMap<String, FishingSessionRecord>(sessionsById)
            val rolloverEvents = ArrayList<HarvestSessionCommitEvent>(1)

            val onRolloverCommitted: (FishingSessionRecord, String) -> Unit = { sealedPrev, rawSessionId ->
                prevRevisions[sealedPrev.sessionId] = sealedPrev
                committedSessions[sealedPrev.sessionId] = sealedPrev
                committedSlices.remove(rawSessionId)
                rolloverEvents.add(
                    HarvestSessionCommitEvent(
                        runId = sealedPrev.runId,
                        dayKey = sealedPrev.dayKey,
                        sessionId = sealedPrev.sessionId,
                        revision = sealedPrev.revision,
                        scene = "fish",
                        reason = "rollover",
                        status = sealedPrev.status,
                        catches = sealedPrev.catches,
                        occurredAtMs = sealedPrev.updatedAtMs,
                    ),
                )
            }

            val mutated = when (phase) {
                PHASE_SESSION_START -> {
                    handleSessionStartLocked(payload, nowMs)
                    true
                }
                PHASE_SESSION_META -> handleSessionMetaLocked(payload, nowMs)
                PHASE_CATCH -> handleCatchLocked(payload, nowMs, runIdHint, onRolloverCommitted)
                PHASE_SESSION_END -> handleSessionEndLocked(payload, nowMs, runIdHint, onRolloverCommitted)
                else -> false
            }
            if (!mutated) {
                eventsToEmit.addAll(rolloverEvents)
                return@synchronized
            }
            val commitEventsToEmit = ArrayList<HarvestSessionCommitEvent>(2)
            for ((sid, rec) in sessionsById.entries.toList()) {
                val before = prevRevisions[sid]
                if (before != rec) {
                    val floor = revisionFloorBySession[sid] ?: 0L
                    val nextRev = maxOf(rec.revision, floor) + 1L
                    val stamped = rec.copy(
                        revision = nextRev,
                        runId = runIdHint ?: rec.runId,
                    )
                    sessionsById[sid] = stamped
                    val reason = when {
                        stamped.status != FishingSessionRecord.STATUS_RUNNING && stamped.rolloverSplit -> "rollover"
                        stamped.status != FishingSessionRecord.STATUS_RUNNING -> "finish"
                        stamped.catches > (before?.catches ?: 0) -> "catch"
                        stamped.radiantCatches > (before?.radiantCatches ?: 0) ||
                            stamped.newCatches > (before?.newCatches ?: 0) -> "upgrade"
                        else -> "progress"
                    }
                    commitEventsToEmit.add(
                        HarvestSessionCommitEvent(
                            runId = stamped.runId,
                            dayKey = stamped.dayKey,
                            sessionId = stamped.sessionId,
                            revision = stamped.revision,
                            scene = "fish",
                            reason = reason,
                            status = stamped.status,
                            catches = stamped.catches,
                            occurredAtMs = nowMs,
                        ),
                    )
                }
            }
            pruneRetentionLocked()
            if (!persistLocked(nowMs)) {
                _persistFailureCount += 1
                sessionsById.clear()
                sessionsById.putAll(committedSessions)
                suppressedSessionIds.clear()
                suppressedSessionIds.addAll(committedSuppressed)
                restoreActiveSlicesLocked(committedSlices)
                seenCaptureIds.clear()
                seenCaptureIds.addAll(committedSeenCaptureIds)
                activeFallbackSessionId = committedFallback
                publishLocked()
                Timber.w(
                    "FishingStatsStore.onMetric persist failed (rolled back): phase=%s, sessionId=%s, failures=%d",
                    phase,
                    payload.extras["session_id"].orEmpty(),
                    _persistFailureCount,
                )
                eventsToEmit.addAll(rolloverEvents)
            } else {
                publishLocked()
                eventsToEmit.addAll(rolloverEvents)
                for (ev in commitEventsToEmit) {
                    revisionFloorBySession[ev.sessionId] = ev.revision
                    eventsToEmit.add(ev)
                }
            }
        }
        for (ev in eventsToEmit) {
            _commitEvents.tryEmit(ev)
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

        val currentSliceId = activeSliceByRawId[sessionId]?.currentSliceId ?: sessionId
        // 单进程同时只执行一个钓鱼任务；若上一场未收到 end 仍停留在 running，自动封口为 interrupted
        for ((id, rec) in sessionsById.entries.toList()) {
            if (id != currentSliceId && rec.status == FishingSessionRecord.STATUS_RUNNING) {
                sessionsById[id] = rec.copy(
                    status = FishingSessionRecord.STATUS_INTERRUPTED,
                    endedAtMs = rec.endedAtMs ?: nowMs,
                    updatedAtMs = nowMs,
                )
            }
        }
        activeSliceByRawId.keys.retainAll(setOf(sessionId))

        val targetQuality = extractStrategyField(payload, "target_quality")
        val patrolStrategy = extractStrategyField(payload, "patrol_strategy")
        val castStrategy = extractStrategyField(payload, "cast_strategy")
        val lineModel = extractStrategyField(payload, "line_model")

        val existing = sessionsById[currentSliceId]
        if (existing != null) {
            val resumed = existing.copy(
                mode = mode.wire,
                status = FishingSessionRecord.STATUS_RUNNING,
                updatedAtMs = nowMs,
                targetQuality = targetQuality ?: existing.targetQuality,
                patrolStrategy = patrolStrategy ?: existing.patrolStrategy,
                castStrategy = castStrategy ?: existing.castStrategy,
                lineModel = lineModel ?: existing.lineModel,
            )
            sessionsById[currentSliceId] = resumed
            if (sessionId !in activeSliceByRawId) {
                activeSliceByRawId[sessionId] = recoverSliceStateLocked(sessionId, resumed)
            }
            return
        }

        val dayKey = serverGameDayKey(nowMs, zoneId)
        val created = FishingSessionRecord(
            sessionId = sessionId,
            dayKey = dayKey,
            mode = mode.wire,
            startedAtMs = nowMs,
            updatedAtMs = nowMs,
            endedAtMs = null,
            durationSecs = 0L,
            status = FishingSessionRecord.STATUS_RUNNING,
            targetQuality = targetQuality,
            patrolStrategy = patrolStrategy,
            castStrategy = castStrategy,
            lineModel = lineModel,
        )
        sessionsById[sessionId] = created
        activeSliceByRawId[sessionId] = ActiveSliceState(
            rawSessionId = sessionId,
            currentSliceId = sessionId,
            dayKey = dayKey,
        )
    }

    private fun handleSessionMetaLocked(payload: ParsedMetricPayload, nowMs: Long): Boolean {
        val targetQuality = extractStrategyField(payload, "target_quality")
        val patrolStrategy = extractStrategyField(payload, "patrol_strategy")
        val castStrategy = extractStrategyField(payload, "cast_strategy")
        val lineModel = extractStrategyField(payload, "line_model")
        if (targetQuality == null && patrolStrategy == null && castStrategy == null && lineModel == null) {
            return false
        }
        val mode = resolveMode(payload)
        val rawSid = resolveRawSessionIdLocked(payload, mode, nowMs)
        if (rawSid in suppressedSessionIds) return false
        val sliceId = activeSliceByRawId[rawSid]?.currentSliceId ?: rawSid
        val existing = sessionsById[sliceId] ?: return false
        val updated = existing.copy(
            updatedAtMs = maxOf(existing.updatedAtMs, nowMs),
            targetQuality = targetQuality ?: existing.targetQuality,
            patrolStrategy = patrolStrategy ?: existing.patrolStrategy,
            castStrategy = castStrategy ?: existing.castStrategy,
            lineModel = lineModel ?: existing.lineModel,
        )
        if (updated == existing) return false
        sessionsById[sliceId] = updated
        return true
    }

    private fun extractStrategyField(payload: ParsedMetricPayload, key: String): String? =
        payload.extras[key]?.trim()?.takeIf(String::isNotEmpty)

    private fun handleCatchLocked(
        payload: ParsedMetricPayload,
        nowMs: Long,
        runIdHint: String?,
        onRolloverCommitted: (FishingSessionRecord, String) -> Unit,
    ): Boolean {
        val mode = resolveMode(payload)
        val durationFromPayload = counterDurationSecs(payload)
        val rawSid = resolveRawSessionIdLocked(payload, mode, nowMs)
        if (rawSid in suppressedSessionIds) return false

        // 按 captureId / capture_id 幂等去重，防止重放或重复日志导致同一尾鱼重复计次
        val captureId = extractCaptureId(payload)
        if (captureId != null) {
            val dedupeKey = "$rawSid|$captureId"
            if (dedupeKey in seenCaptureIds) {
                return false
            }
            rememberCaptureIdLocked(dedupeKey)
        }

        val (slice, existingInitial) = ensureActiveSliceLocked(rawSid, mode, nowMs, durationFromPayload)
        if (slice.currentSliceId in suppressedSessionIds) return false

        val existing = rolloverIfNeededLocked(
            slice = slice,
            existing = existingInitial,
            nowMs = nowMs,
            incomingDurationSecs = durationFromPayload,
            requirePostBoundaryActivity = false,
            endPayload = null,
            runIdHint = runIdHint,
            onRolloverCommitted = onRolloverCommitted,
        ) ?: run {
            if (captureId != null) {
                seenCaptureIds.remove("$rawSid|$captureId")
            }
            return false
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

        val deltaCatches = counterInt(payload, "catches")?.let { (it - slice.baseCatches).coerceAtLeast(0) } ?: 0
        val deltaCasts = counterInt(payload, "casts")?.let { (it - slice.baseCasts).coerceAtLeast(0) } ?: 0
        val deltaRed = counterInt(payload, "red_events")?.let { (it - slice.baseRedEvents).coerceAtLeast(0) } ?: 0
        val deltaEats = counterInt(payload, "eats")?.let { (it - slice.baseEats).coerceAtLeast(0) } ?: 0
        val deltaEscaped = counterInt(payload, "escaped")?.let { (it - slice.baseEscaped).coerceAtLeast(0) } ?: 0
        val deltaBiteTimeouts = counterInt(payload, "bite_timeouts")?.let { (it - slice.baseBiteTimeouts).coerceAtLeast(0) } ?: 0
        val deltaReelTimeouts = counterInt(payload, "reel_timeouts")?.let { (it - slice.baseReelTimeouts).coerceAtLeast(0) } ?: 0
        val deltaTimeouts = counterInt(payload, "timeouts")?.let { (it - slice.baseTimeouts).coerceAtLeast(0) } ?: 0
        val deltaRadiant = counterInt(payload, "radiant_catches")?.let { (it - slice.baseRadiant).coerceAtLeast(0) } ?: 0
        val deltaNew = counterInt(payload, "new_catches")?.let { (it - slice.baseNew).coerceAtLeast(0) } ?: 0
        val deltaDuration = durationFromPayload?.let { (it - slice.baseDurationSecs).coerceAtLeast(0L) }

        val nextCatches = maxOf(existing.catches + 1, deltaCatches)
        val nextCasts = maxOf(existing.casts, deltaCasts)
        val nextRed = maxOf(existing.redEvents, deltaRed)
        val nextEats = maxOf(existing.eats, deltaEats)
        val nextEscaped = maxOf(existing.escaped, deltaEscaped)
        val nextBiteTimeouts = maxOf(existing.biteTimeouts, deltaBiteTimeouts)
        val nextReelTimeouts = maxOf(existing.reelTimeouts, deltaReelTimeouts)
        val nextTimeouts = maxOf(existing.timeouts, deltaTimeouts, nextBiteTimeouts + nextReelTimeouts)

        val nextGoldRarity = existing.goldRarityCatches + if (resolvedRarity == FishRarity.GOLD) 1 else 0
        val nextPurpleRarity = existing.purpleRarityCatches + if (resolvedRarity == FishRarity.PURPLE) 1 else 0
        val nextNormalRarity = existing.normalRarityCatches + if (resolvedRarity == FishRarity.NORMAL) 1 else 0
        val nextUnknownRarity = existing.unknownRarityCatches + if (resolvedRarity == FishRarity.UNKNOWN) 1 else 0

        val nextGoldShadow = existing.goldShadowCatches + if (isGoldShadow) 1 else 0
        val nextRadiant = maxOf(existing.radiantCatches + if (isRadiant) 1 else 0, deltaRadiant)
        val nextNew = maxOf(existing.newCatches + if (isNew) 1 else 0, deltaNew)
        val elapsedFallback = ((nowMs - existing.startedAtMs) / 1000L).coerceAtLeast(0L)
        val nextDuration = maxOf(existing.durationSecs, deltaDuration ?: elapsedFallback)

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
            biteTimeouts = nextBiteTimeouts,
            reelTimeouts = nextReelTimeouts,
            timeouts = nextTimeouts,
            redEvents = nextRed,
            fishCounts = nextFishCounts,
            radiantFishCounts = nextRadiantFish,
            fishRarityHints = nextHints,
        )
        sessionsById[slice.currentSliceId] = FishingStatsAggregator.sanitizeSession(updated)
        return true
    }

    private fun extractCaptureId(payload: ParsedMetricPayload): String? {
        val fromExtras = payload.extras["capture_id"]?.trim()?.takeIf(String::isNotEmpty)
            ?: payload.extras["captureId"]?.trim()?.takeIf(String::isNotEmpty)
        if (fromExtras != null) return fromExtras
        val numeric = (payload.counters["capture_id"] ?: payload.counters["captureId"])
            ?.takeIf(Double::isFinite)
            ?: return null
        val asLong = numeric.toLong()
        return if (asLong.toDouble() == numeric) asLong.toString() else numeric.toString()
    }

    private fun rememberCaptureIdLocked(dedupeKey: String) {
        seenCaptureIds.add(dedupeKey)
        while (seenCaptureIds.size > MAX_SEEN_CAPTURE_IDS) {
            val oldest = seenCaptureIds.iterator().next()
            seenCaptureIds.remove(oldest)
        }
    }

    private fun handleSessionEndLocked(
        payload: ParsedMetricPayload,
        nowMs: Long,
        runIdHint: String?,
        onRolloverCommitted: (FishingSessionRecord, String) -> Unit,
    ): Boolean {
        val mode = resolveMode(payload)
        val durationFromPayload = counterDurationSecs(payload)
        val rawSid = resolveRawSessionIdLocked(payload, mode, nowMs)
        if (suppressedSessionIds.remove(rawSid)) {
            activeSliceByRawId.remove(rawSid)?.let { suppressedSessionIds.remove(it.currentSliceId) }
            if (rawSid == activeFallbackSessionId) activeFallbackSessionId = null
            return false
        }

        val (slice, existingInitial) = ensureActiveSliceLocked(rawSid, mode, nowMs, durationFromPayload)
        if (suppressedSessionIds.remove(slice.currentSliceId)) {
            activeSliceByRawId.remove(rawSid)
            if (rawSid == activeFallbackSessionId || slice.currentSliceId == activeFallbackSessionId) {
                activeFallbackSessionId = null
            }
            return false
        }

        val existing = rolloverIfNeededLocked(
            slice = slice,
            existing = existingInitial,
            nowMs = nowMs,
            incomingDurationSecs = durationFromPayload,
            requirePostBoundaryActivity = true,
            endPayload = payload,
            runIdHint = runIdHint,
            onRolloverCommitted = onRolloverCommitted,
        ) ?: return false

        val finalStatus = normalizeEndStatus(payload.extras["status"])
        val rawInterruptReason = (payload.extras["interrupt_reason"] ?: payload.extras["stop_reason"])
            ?.trim()
            ?.takeIf(String::isNotEmpty)
        val finalInterruptReason = if (finalStatus == FishingSessionRecord.STATUS_INTERRUPTED) {
            rawInterruptReason ?: existing.interruptReason
        } else {
            null
        }

        val deltaCasts = counterInt(payload, "casts")?.let { (it - slice.baseCasts).coerceAtLeast(0) } ?: 0
        val deltaCatches = counterInt(payload, "catches")?.let { (it - slice.baseCatches).coerceAtLeast(0) } ?: 0
        val deltaRadiant = counterInt(payload, "radiant_catches")?.let { (it - slice.baseRadiant).coerceAtLeast(0) } ?: 0
        val deltaNew = counterInt(payload, "new_catches")?.let { (it - slice.baseNew).coerceAtLeast(0) } ?: 0
        val deltaRed = counterInt(payload, "red_events")?.let { (it - slice.baseRedEvents).coerceAtLeast(0) } ?: 0
        val deltaEats = counterInt(payload, "eats")?.let { (it - slice.baseEats).coerceAtLeast(0) } ?: 0
        val deltaEscaped = counterInt(payload, "escaped")?.let { (it - slice.baseEscaped).coerceAtLeast(0) } ?: 0
        val deltaBiteTimeouts = counterInt(payload, "bite_timeouts")?.let { (it - slice.baseBiteTimeouts).coerceAtLeast(0) } ?: 0
        val deltaReelTimeouts = counterInt(payload, "reel_timeouts")?.let { (it - slice.baseReelTimeouts).coerceAtLeast(0) } ?: 0
        val deltaTimeouts = counterInt(payload, "timeouts")?.let { (it - slice.baseTimeouts).coerceAtLeast(0) } ?: 0
        val deltaDuration = durationFromPayload?.let { (it - slice.baseDurationSecs).coerceAtLeast(0L) }

        val finalCasts = maxOf(existing.casts, deltaCasts)
        val finalCatches = maxOf(existing.catches, deltaCatches)
        val finalRadiant = maxOf(existing.radiantCatches, deltaRadiant)
        val finalNew = maxOf(existing.newCatches, deltaNew)
        val finalRed = maxOf(existing.redEvents, deltaRed)
        val finalEats = maxOf(existing.eats, deltaEats)
        val finalEscaped = maxOf(existing.escaped, deltaEscaped)
        val finalBiteTimeouts = maxOf(existing.biteTimeouts, deltaBiteTimeouts)
        val finalReelTimeouts = maxOf(existing.reelTimeouts, deltaReelTimeouts)
        val finalTimeouts = maxOf(existing.timeouts, deltaTimeouts, finalBiteTimeouts + finalReelTimeouts)
        val elapsedFallback = ((nowMs - existing.startedAtMs) / 1000L).coerceAtLeast(0L)
        val finalDuration = maxOf(existing.durationSecs, deltaDuration ?: elapsedFallback)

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
            biteTimeouts = finalBiteTimeouts,
            reelTimeouts = finalReelTimeouts,
            timeouts = finalTimeouts,
            redEvents = finalRed,
            targetQuality = extractStrategyField(payload, "target_quality") ?: existing.targetQuality,
            patrolStrategy = extractStrategyField(payload, "patrol_strategy") ?: existing.patrolStrategy,
            castStrategy = extractStrategyField(payload, "cast_strategy") ?: existing.castStrategy,
            lineModel = extractStrategyField(payload, "line_model") ?: existing.lineModel,
        )
        sessionsById[slice.currentSliceId] = FishingStatsAggregator.sanitizeSession(updated)
        activeSliceByRawId.remove(rawSid)
        if (rawSid == activeFallbackSessionId || slice.currentSliceId == activeFallbackSessionId) {
            activeFallbackSessionId = null
        }
        return true
    }

    /**
     * 按本地时区 06:00 边界决定是否将当前运行中场次切分到新游戏日。
     *
     * 关键约束：
     * 1. 若发生系统时钟回拨（`targetDayKey <= slice.dayKey`），保持原片不动；
     * 2. 若旧片尚无实质活动（0 抛竿/0 钓获/0 补食/0 脱钩/0 超时/0 红线），直接原地迁移 `dayKey` 与
     *    `startedAtMs`，避免产生空幽灵片；
     * 3. 跨越 >24h 多日时，旧片在次日 06:00 封口、新片在 `targetDayKey` 06:00 开启，中间空日不建空片；
     * 4. 被切走的旧片置 `STATUS_COMPLETED + rolloverSplit = true + interruptReason = null`，避免被
     *    [FishingStatsAggregator.sanitizeSession] 与 UI 误判为异常中断，真实中断原因仅落入末片；
     * 5. 对齐上游 #376：旧片封口必须先落盘成功才推进新片；若落盘失败则完整回滚旧片并置 `rolloverBlocked=true`
     *    返回 `null`，阻止 06:00+ 数据写入旧片，待下次调用先补写旧片再切日。
     */
    private fun rolloverIfNeededLocked(
        slice: ActiveSliceState,
        existing: FishingSessionRecord,
        nowMs: Long,
        incomingDurationSecs: Long?,
        requirePostBoundaryActivity: Boolean,
        endPayload: ParsedMetricPayload?,
        runIdHint: String?,
        onRolloverCommitted: (FishingSessionRecord, String) -> Unit,
    ): FishingSessionRecord? {
        val targetDayKey = serverGameDayKey(nowMs, zoneId)
        if (targetDayKey <= slice.dayKey) {
            slice.rolloverBlocked = false
            return existing
        }

        val targetDayStartMs = gameDayStartEpochMs(targetDayKey, zoneId)
        if (!hasSubstantialActivity(existing)) {
            val migrated = existing.copy(
                dayKey = targetDayKey,
                startedAtMs = targetDayStartMs,
                updatedAtMs = nowMs,
            )
            slice.dayKey = targetDayKey
            slice.rolloverBlocked = false
            sessionsById[slice.currentSliceId] = migrated
            return migrated
        }

        val prevDayNextKey = LocalDate.parse(slice.dayKey)
            .plusDays(1)
            .format(DateTimeFormatter.ISO_LOCAL_DATE)
        val prevDayEndMs = gameDayStartEpochMs(prevDayNextKey, zoneId)
        val wallToPrevDayEnd = ((prevDayEndMs - existing.startedAtMs) / 1000L).coerceAtLeast(0L)
        val remainingIncoming = incomingDurationSecs?.let { (it - slice.baseDurationSecs).coerceAtLeast(0L) }
        val prevFinalDuration = if (remainingIncoming != null) {
            maxOf(existing.durationSecs, wallToPrevDayEnd)
                .coerceAtMost(maxOf(existing.durationSecs, remainingIncoming))
        } else {
            maxOf(existing.durationSecs, wallToPrevDayEnd)
        }

        if (requirePostBoundaryActivity) {
            val hasCounterDelta = endPayload != null && (
                (counterInt(endPayload, "casts") ?: 0) > slice.baseCasts + existing.casts ||
                    (counterInt(endPayload, "catches") ?: 0) > slice.baseCatches + existing.catches ||
                    (counterInt(endPayload, "eats") ?: 0) > slice.baseEats + existing.eats ||
                    (counterInt(endPayload, "escaped") ?: 0) > slice.baseEscaped + existing.escaped ||
                    (counterInt(endPayload, "bite_timeouts") ?: 0) > slice.baseBiteTimeouts + existing.biteTimeouts ||
                    (counterInt(endPayload, "reel_timeouts") ?: 0) > slice.baseReelTimeouts + existing.reelTimeouts ||
                    (counterInt(endPayload, "timeouts") ?: 0) > slice.baseTimeouts + existing.timeouts ||
                    (counterInt(endPayload, "red_events") ?: 0) > slice.baseRedEvents + existing.redEvents
                )
            val hasDurationDelta = nowMs > targetDayStartMs ||
                (incomingDurationSecs != null && incomingDurationSecs > slice.baseDurationSecs + prevFinalDuration)
            if (!hasCounterDelta && !hasDurationDelta) {
                slice.rolloverBlocked = false
                return existing
            }
        }

        val sealedFloor = revisionFloorBySession[slice.currentSliceId] ?: 0L
        val sealedRevision = maxOf(existing.revision, sealedFloor) + 1L
        val sealedPrev = FishingStatsAggregator.sanitizeSession(
            existing.copy(
                status = FishingSessionRecord.STATUS_COMPLETED,
                interruptReason = null,
                rolloverSplit = true,
                parentSessionId = existing.parentSessionId ?: slice.rawSessionId,
                endedAtMs = prevDayEndMs,
                updatedAtMs = prevDayEndMs,
                durationSecs = prevFinalDuration,
                revision = sealedRevision,
                runId = runIdHint ?: existing.runId,
            ),
        )
        sessionsById[slice.currentSliceId] = sealedPrev
        if (!persistLocked(prevDayEndMs)) {
            // 跨日封口落盘失败：完整回滚旧片状态并保持 dayKey/slice 不变，等待下次调用重试。
            sessionsById[slice.currentSliceId] = existing
            slice.rolloverBlocked = true
            _persistFailureCount += 1
            Timber.w(
                "FishingStatsStore.rolloverIfNeededLocked persist failed: rawSessionId=%s, dayKey=%s, failures=%d",
                slice.rawSessionId,
                slice.dayKey,
                _persistFailureCount,
            )
            return null
        }
        slice.rolloverBlocked = false
        revisionFloorBySession[sealedPrev.sessionId] = sealedPrev.revision
        onRolloverCommitted(sealedPrev, slice.rawSessionId)

        slice.baseCasts += sealedPrev.casts
        slice.baseCatches += sealedPrev.catches
        slice.baseRadiant += sealedPrev.radiantCatches
        slice.baseNew += sealedPrev.newCatches
        slice.baseRedEvents += sealedPrev.redEvents
        slice.baseEats += sealedPrev.eats
        slice.baseEscaped += sealedPrev.escaped
        slice.baseBiteTimeouts += sealedPrev.biteTimeouts
        slice.baseReelTimeouts += sealedPrev.reelTimeouts
        slice.baseTimeouts += sealedPrev.timeouts
        slice.baseDurationSecs += sealedPrev.durationSecs

        val nextSliceId = allocateSliceIdLocked(slice.rawSessionId, targetDayKey)
        slice.sliceIndex += 1
        slice.currentSliceId = nextSliceId
        slice.dayKey = targetDayKey

        val fresh = FishingSessionRecord(
            sessionId = nextSliceId,
            dayKey = targetDayKey,
            mode = sealedPrev.mode,
            startedAtMs = targetDayStartMs,
            updatedAtMs = nowMs,
            endedAtMs = null,
            durationSecs = 0L,
            status = FishingSessionRecord.STATUS_RUNNING,
            rolloverSplit = false,
            parentSessionId = slice.rawSessionId,
            targetQuality = sealedPrev.targetQuality,
            patrolStrategy = sealedPrev.patrolStrategy,
            castStrategy = sealedPrev.castStrategy,
            lineModel = sealedPrev.lineModel,
        )
        sessionsById[nextSliceId] = fresh
        return fresh
    }

    private fun ensureActiveSliceLocked(
        rawSid: String,
        mode: FishingMode,
        nowMs: Long,
        durationFromPayload: Long?,
    ): Pair<ActiveSliceState, FishingSessionRecord> {
        activeSliceByRawId[rawSid]?.let { slice ->
            sessionsById[slice.currentSliceId]?.let { rec -> return slice to rec }
        }

        val recoveredRec = sessionsById.values
            .lastOrNull {
                (it.sessionId == rawSid || it.parentSessionId == rawSid) &&
                    it.status == FishingSessionRecord.STATUS_RUNNING
            }
            ?: sessionsById[rawSid]

        if (recoveredRec != null) {
            val state = recoverSliceStateLocked(rawSid, recoveredRec)
            activeSliceByRawId[rawSid] = state
            return state to recoveredRec
        }

        val estimatedStart = if (durationFromPayload != null && durationFromPayload > 0L) {
            (nowMs - durationFromPayload * 1000L).coerceAtLeast(0L)
        } else {
            nowMs
        }
        val initialDayKey = serverGameDayKey(estimatedStart, zoneId)
        val created = FishingSessionRecord(
            sessionId = rawSid,
            dayKey = initialDayKey,
            mode = mode.wire,
            startedAtMs = estimatedStart,
            updatedAtMs = nowMs,
            status = FishingSessionRecord.STATUS_RUNNING,
        )
        val state = ActiveSliceState(
            rawSessionId = rawSid,
            currentSliceId = rawSid,
            dayKey = initialDayKey,
        )
        activeSliceByRawId[rawSid] = state
        return state to created
    }

    /** 进程重载或孤立事件到达时，依据已落盘的同族旧片重建基线，避免重复计入历史切片计数。 */
    private fun recoverSliceStateLocked(
        rawSid: String,
        currentRec: FishingSessionRecord,
    ): ActiveSliceState {
        var baseCasts = 0
        var baseCatches = 0
        var baseRadiant = 0
        var baseNew = 0
        var baseRed = 0
        var baseEats = 0
        var baseEscaped = 0
        var baseBiteTimeouts = 0
        var baseReelTimeouts = 0
        var baseTimeouts = 0
        var baseDuration = 0L
        var siblingCount = 0
        for (rec in sessionsById.values) {
            if (rec.sessionId == currentRec.sessionId) continue
            if (rec.sessionId != rawSid && rec.parentSessionId != rawSid) continue
            siblingCount += 1
            baseCasts += rec.casts
            baseCatches += rec.catches
            baseRadiant += rec.radiantCatches
            baseNew += rec.newCatches
            baseRed += rec.redEvents
            baseEats += rec.eats
            baseEscaped += rec.escaped
            baseBiteTimeouts += rec.biteTimeouts
            baseReelTimeouts += rec.reelTimeouts
            baseTimeouts += rec.timeouts
            baseDuration += rec.durationSecs
        }
        return ActiveSliceState(
            rawSessionId = rawSid,
            currentSliceId = currentRec.sessionId,
            dayKey = currentRec.dayKey,
            sliceIndex = siblingCount,
            baseCasts = baseCasts,
            baseCatches = baseCatches,
            baseRadiant = baseRadiant,
            baseNew = baseNew,
            baseRedEvents = baseRed,
            baseEats = baseEats,
            baseEscaped = baseEscaped,
            baseBiteTimeouts = baseBiteTimeouts,
            baseReelTimeouts = baseReelTimeouts,
            baseTimeouts = baseTimeouts,
            baseDurationSecs = baseDuration,
        )
    }

    private fun allocateSliceIdLocked(rawSid: String, targetDayKey: String): String {
        val base = "${rawSid}__$targetDayKey"
        if (base !in sessionsById) return base
        var seq = 2
        while ("${base}_$seq" in sessionsById) {
            seq += 1
        }
        return "${base}_$seq"
    }

    private fun hasSubstantialActivity(rec: FishingSessionRecord): Boolean =
        rec.casts > 0 ||
            rec.catches > 0 ||
            rec.eats > 0 ||
            rec.escaped > 0 ||
            rec.biteTimeouts > 0 ||
            rec.reelTimeouts > 0 ||
            rec.timeouts > 0 ||
            rec.redEvents > 0

    private fun snapshotActiveSlicesLocked(): LinkedHashMap<String, ActiveSliceState> {
        val copy = LinkedHashMap<String, ActiveSliceState>(activeSliceByRawId.size)
        for ((k, v) in activeSliceByRawId) {
            copy[k] = v.copy()
        }
        return copy
    }

    private fun restoreActiveSlicesLocked(snapshot: Map<String, ActiveSliceState>) {
        activeSliceByRawId.clear()
        for ((k, v) in snapshot) {
            activeSliceByRawId[k] = v.copy()
        }
    }

    private fun resolveRawSessionIdLocked(
        payload: ParsedMetricPayload,
        mode: FishingMode,
        nowMs: Long,
    ): String {
        val raw = payload.extras["session_id"]?.trim().orEmpty()
        if (raw.isNotEmpty()) return raw
        activeFallbackSessionId?.let { return it }
        activeSliceByRawId.values.lastOrNull()?.let { return it.rawSessionId }
        sessionsById.values.lastOrNull { it.status == FishingSessionRecord.STATUS_RUNNING }?.let {
            return it.parentSessionId ?: it.sessionId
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
        if (persistBlocked) {
            Timber.e("Blocked fishing ledger persist due to unresolved dual corruption: %s", ledgerFile.absolutePath)
            return false
        }
        val fileModel = FishingLedgerFile(
            schemaVersion = FISHING_STATS_SCHEMA_VERSION,
            updatedAtMs = nowMs,
            sessions = sessionsById.values.toList(),
        )
        val encoded = runCatching {
            FishingStatsJson.encodeToString(FishingLedgerFile.serializer(), fileModel)
        }.onFailure { err ->
            Timber.w(err, "Failed to encode fishing stats ledger")
        }.getOrNull() ?: return false

        val result = AtomicFileStore.writeTextAtomic(
            target = ledgerFile,
            content = encoded,
            maintainBackup = true,
            existingValidator = ::isValidLedgerJson,
        )
        if (!result.ok) {
            Timber.w(result.cause, "Failed to persist fishing stats ledger [%s]: %s", result.errorCode, result.errorMessage)
            _lastStorageError.value = result.toErrorInfo(nowMs)
            return false
        }
        return true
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
        const val PHASE_SESSION_META = "fish_session_meta"
        const val PHASE_CATCH = "fish_catch"
        const val PHASE_SESSION_END = "fish_session_end"
        const val LEDGER_FILE_NAME = "ledger.json"
        const val MAX_DAYS = 400
        const val MAX_SESSIONS_PER_DAY = 200
        const val MAX_SEEN_CAPTURE_IDS = 2048

        val FISHING_METRIC_PHASES: Set<String> = setOf(
            PHASE_SESSION_START,
            PHASE_SESSION_META,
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
    private var clockProvider: () -> Long = System::currentTimeMillis
    private var zoneProvider: ZoneId = ZoneId.systemDefault()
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
            clockProvider = clock
            zoneProvider = zoneId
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

    /** 多账号分账切换目录时的最小注入入口；目标目录未变化时原地复用，避免丢失运行期内存切片态。 */
    fun switchStorageDir(storageDir: File): FishingStatsStore = synchronized(lock) {
        val current = store
        if (current != null && AtomicFileStore.sameCanonicalPath(current.storageDirectory, storageDir)) {
            return@synchronized current
        }
        val created = FishingStatsStore(storageDir = storageDir, clock = clockProvider, zoneId = zoneProvider)
        store = created
        _state.value = created.state.value
        created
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

    fun deleteSession(sessionId: String): Boolean {
        synchronized(lock) {
            val active = store ?: return false
            val ok = active.deleteSession(sessionId)
            _state.value = active.state.value
            return ok
        }
    }

    fun currentStore(): FishingStatsStore? = synchronized(lock) { store }

    /** 只读查询指定游戏日（`YYYY-MM-DD`）的渔获六项小结；账本尚未初始化时返回空快照。 */
    fun queryDaySummary(dayKey: String): FishingSummarySnapshot = synchronized(lock) {
        store?.queryDaySummary(dayKey) ?: FishingSummarySnapshot.EMPTY
    }

    /** 只读查询当前游戏日的渔获六项小结。 */
    fun queryTodaySummary(): FishingSummarySnapshot = synchronized(lock) {
        store?.queryTodaySummary() ?: FishingSummarySnapshot.EMPTY
    }

    /** 只读查询当前游戏日的渔获六项小结与合规估算收益快照。 */
    fun queryTodaySummaryWithProfit(
        estimator: FishProfitEstimator,
        options: FishProfitOptions = FishProfitOptions.DEFAULT,
    ): FishingSummaryWithProfit = synchronized(lock) {
        store?.queryTodaySummaryWithProfit(estimator, options) ?: FishingSummaryWithProfit()
    }

    /** 只读查询单轮运行时间窗内的渔获六项小结（自动囊括跨 06:00 切分切片）。 */
    fun queryRunSummary(
        windowStartMs: Long,
        windowEndMs: Long = System.currentTimeMillis(),
        toleranceMs: Long = 2_000L,
    ): FishingSummarySnapshot = synchronized(lock) {
        store?.queryRunSummary(windowStartMs, windowEndMs, toleranceMs) ?: FishingSummarySnapshot.EMPTY
    }

    /** 只读查询单轮运行时间窗内的渔获六项小结与合规估算收益快照。 */
    fun queryRunSummaryWithProfit(
        windowStartMs: Long,
        windowEndMs: Long = System.currentTimeMillis(),
        estimator: FishProfitEstimator,
        options: FishProfitOptions = FishProfitOptions.DEFAULT,
        toleranceMs: Long = 2_000L,
    ): FishingSummaryWithProfit = synchronized(lock) {
        store?.queryRunSummaryWithProfit(windowStartMs, windowEndMs, estimator, options, toleranceMs)
            ?: FishingSummaryWithProfit()
    }

    /** 只读查询与单轮任务时间窗相交的钓鱼会话列表（按 `parentSessionId` 自动合并跨 06:00 切片）。 */
    fun queryRunSessions(
        windowStartMs: Long,
        windowEndMs: Long = System.currentTimeMillis(),
        toleranceMs: Long = 2_000L,
    ): List<FishingSessionRecord> = synchronized(lock) {
        store?.queryRunSessions(windowStartMs, windowEndMs, toleranceMs).orEmpty()
    }

    /** 只读查询同一原始 `session_id` 切分出的全部有序切片。 */
    fun querySessionFamily(rawSessionId: String): List<FishingSessionRecord> = synchronized(lock) {
        store?.querySessionFamily(rawSessionId).orEmpty()
    }

    internal fun resetForTest() {
        synchronized(lock) {
            store = null
            pendingBeforeInit.clear()
            _state.value = FishingLedgerSnapshot.EMPTY
        }
    }
}
