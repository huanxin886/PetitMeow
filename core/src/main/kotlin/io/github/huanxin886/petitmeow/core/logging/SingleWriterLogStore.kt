package io.github.huanxin886.petitmeow.core.logging

import io.github.huanxin886.petitmeow.core.pi.PiConfigAck
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import io.github.huanxin886.petitmeow.core.pi.PiRunConfigStamp
import java.io.BufferedOutputStream
import java.io.File
import java.io.FileOutputStream
import java.nio.charset.StandardCharsets
import java.time.Instant
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.channels.BufferOverflow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.Json

/** 结构化事件写入结果：记录幂等去重、源内序号缺口检测、过载丢弃与写盘降级状态。 */
data class StructuredAppendResult(
    val accepted: Boolean,
    val deduplicated: Boolean = false,
    val droppedByOverload: Boolean = false,
    val degradedToMemory: Boolean = false,
    val sourceSeqGapDetected: Boolean = false,
    val expectedSourceSeq: Long? = null,
    val assignedSeq: Long? = null,
)

/**
 * 仅由 `:app` 主进程持有的单写者结构化日志引擎。
 *
 * 容错与分离红线：
 * 1. 所有 SQLite 变更串行在 parallelism=1 的写入通道，绝不允许多进程直接开库；
 * 2. 队列过载仅丢弃非关键采样指标并累计 dropped 计数，`critical = true`（终态/首因/停止/授权失败）走独立可靠通道与内存环；
 * 3. SQLite 初始化失败、磁盘满或写盘异常自动降级到有界内存摘要并标“诊断记录不完整”，绝不抛异常阻塞停机或触控释放。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class SingleWriterLogStore(
    private val backend: SqliteLogBackend,
    baseDispatcher: CoroutineDispatcher = Dispatchers.IO,
    private val inMemoryRingCapacity: Int = 512,
    private val maxPersistedRows: Int = 50_000,
    private val criticalRingCapacity: Int = 256,
    private val maxPendingNonCritical: Int = 512,
    val appSessionId: String = "app-${System.currentTimeMillis()}",
    pruneCheckInterval: Int = defaultPruneCheckInterval(maxPersistedRows),
    pruneHysteresisRows: Int = defaultPruneHysteresisRows(maxPersistedRows),
    maxClosedSnapshots: Int = DEFAULT_MAX_CLOSED_SNAPSHOTS,
) : AutoCloseable {

    private val effectivePruneCheckInterval: Int = pruneCheckInterval.coerceAtLeast(1)
    private val effectivePruneHysteresisRows: Int = pruneHysteresisRows.coerceAtLeast(0)
    private val effectiveMaxClosedSnapshots: Int = maxClosedSnapshots.coerceAtLeast(0)
    private val pruneTriggerThreshold: Long =
        maxPersistedRows.coerceAtLeast(0).toLong() + effectivePruneHysteresisRows.toLong()
    /** 仅在 backendLock 临界区内读写，统计距上次行数检查后累计写入的条数，避免每行落库都触发全表 COUNT(*)。 */
    private var legacyWritesSincePruneCheck: Int = 0
    private var structuredWritesSincePruneCheck: Int = 0

    private val writerLane: CoroutineDispatcher = baseDispatcher.limitedParallelism(1)
    private val ringLock = Any()
    /** 串行保护底层 SQLite 句柄关闭与 writerLane 读写，杜绝并发 close() 触发 use-after-close（AR-024）。 */
    private val backendLock = Any()
    private val recentRing = ArrayDeque<LogEvent>(inMemoryRingCapacity)
    private val structuredRing = ArrayDeque<StructuredLogEvent>(inMemoryRingCapacity)
    /** 关键事件（终态/首因/停止/授权失败）独立有界内存环，避免被高频非关键指标冲刷淘汰。 */
    private val criticalRing = ArrayDeque<StructuredLogEvent>(criticalRingCapacity)
    private data class SourceSeqScope(
        val appSessionId: String,
        val executionId: String,
        val source: String,
    )

    private val seenEventIds = LinkedHashSet<String>()
    private val lastSourceSeqByScope = LinkedHashMap<SourceSeqScope, Long>()
    private val memorySnapshots = LinkedHashMap<String, AuthoritativeRunSnapshot>()

    private val nextSeq = AtomicLong(0L)
    private val pendingNonCritical = AtomicInteger(0)
    private val droppedMetricsCount = AtomicLong(0L)
    private val droppedNonCriticalCount = AtomicLong(0L)

    private val jsonLineCodec = Json {
        encodeDefaults = true
        explicitNulls = false
    }

    private val _liveEvents = MutableSharedFlow<LogEvent>(
        extraBufferCapacity = 256,
        onBufferOverflow = BufferOverflow.DROP_OLDEST,
    )
    val liveEvents: SharedFlow<LogEvent> = _liveEvents.asSharedFlow()

    private val _liveStructuredEvents = MutableSharedFlow<StructuredLogEvent>(
        extraBufferCapacity = 256,
        onBufferOverflow = BufferOverflow.DROP_OLDEST,
    )
    val liveStructuredEvents: SharedFlow<StructuredLogEvent> = _liveStructuredEvents.asSharedFlow()

    private val _health = MutableStateFlow(DiagnosticsHealth())
    val health: StateFlow<DiagnosticsHealth> = _health.asStateFlow()

    @Volatile
    private var schemaReady = false

    @Volatile
    private var backendDegraded = false

    @Volatile
    private var closed = false

    @Volatile
    private var degradeReason: String? = null

    fun currentHealth(): DiagnosticsHealth = _health.value

    suspend fun ensureInitialized() {
        if (closed || schemaReady || backendDegraded) return
        withContext(writerLane) {
            synchronized(backendLock) {
                ensureInitializedLocked()
            }
        }
    }

    private fun ensureInitializedLocked(): Boolean {
        if (closed) return false
        // 必须先判 backendDegraded 再判 schemaReady：磁盘满等运行期写失败发生在建表之后，
        // 若先返回 schemaReady=true 会导致查询继续命中空 SQLite 而跳过内存环兜底。
        if (backendDegraded) return false
        if (schemaReady) return true
        return try {
            backend.initializeSchema()
            schemaReady = true
            true
        } catch (t: Throwable) {
            rethrowFatalOrCancellation(t)
            markDegraded("sqlite_init_failed:${t::class.simpleName}:${t.message.orEmpty()}")
            false
        }
    }

    private fun rethrowFatalOrCancellation(t: Throwable) {
        if (t is CancellationException || t is Error) throw t
    }

    suspend fun append(event: LogEvent) {
        appendBatch(listOf(event))
    }

    suspend fun appendBatch(events: List<LogEvent>) {
        if (events.isEmpty()) return
        // 入库及进内存环前强制经 UnifiedRedactor 脱敏，确保本地 SQLite 与实时流不残留敏感明文
        val sanitizedEvents = events.map { UnifiedRedactor.redactLogEvent(it, RedactionProfile.LOCAL_DIAG) }
        synchronized(ringLock) {
            for (event in sanitizedEvents) {
                if (recentRing.size >= inMemoryRingCapacity) {
                    recentRing.removeFirst()
                }
                recentRing.addLast(event)
            }
        }
        for (event in sanitizedEvents) {
            _liveEvents.tryEmit(event)
        }
        withContext(writerLane) {
            synchronized(backendLock) {
                if (!ensureInitializedLocked()) return@withContext
                try {
                    backend.insertBatch(sanitizedEvents)
                    legacyWritesSincePruneCheck += sanitizedEvents.size
                    if (legacyWritesSincePruneCheck >= effectivePruneCheckInterval) {
                        legacyWritesSincePruneCheck = 0
                        if (backend.countAll().toLong() > pruneTriggerThreshold) {
                            backend.pruneOldestBeyond(maxPersistedRows)
                        }
                    }
                } catch (t: Throwable) {
                    rethrowFatalOrCancellation(t)
                    markDegraded("sqlite_write_failed:${t::class.simpleName}:${t.message.orEmpty()}")
                }
            }
        }
    }

    /**
     * 写入统一 v2 结构化事件。
     *
     * - `eventId` 幂等去重；
     * - 同 `source` 下 `sourceSeq` 去重并检测序号缺口；
     * - 非关键事件在写队列积压超限时丢弃并计 dropped；`critical = true` 永不因过载丢弃；
     * - SQLite 不可用/磁盘满时安全降级到内存环，绝不抛异常阻断调用方。
     */
    suspend fun appendStructured(
        event: StructuredLogEvent,
        isMetric: Boolean = false,
        dynamicSecrets: Collection<String> = emptyList(),
    ): StructuredAppendResult {
        val clean = ObservabilityRedactor.redactStructuredEvent(event, dynamicSecrets)

        var gapDetected = false
        var expectedSeq: Long? = null
        var reservedNonCritical = false
        val stamped: StructuredLogEvent

        try {
            synchronized(ringLock) {
                if (clean.eventId.isNotBlank() && clean.eventId in seenEventIds) {
                    return StructuredAppendResult(accepted = false, deduplicated = true)
                }

                val scopeKey = if (clean.sourceSeq != null) {
                    SourceSeqScope(
                        appSessionId = clean.appSessionId,
                        executionId = clean.executionId.orEmpty(),
                        source = clean.source,
                    )
                } else {
                    null
                }
                if (clean.sourceSeq != null && scopeKey != null) {
                    val prev = lastSourceSeqByScope[scopeKey]
                    if (prev != null) {
                        if (clean.sourceSeq <= prev) {
                            return StructuredAppendResult(accepted = false, deduplicated = true)
                        }
                        if (clean.sourceSeq > prev + 1L) {
                            gapDetected = true
                            expectedSeq = prev + 1L
                        }
                    }
                }

                // 在 ringLock 临界区内原子检查并预留非关键事件配额，杜绝多协程同时穿透上限
                if (!clean.critical) {
                    val queued = pendingNonCritical.get()
                    if (queued >= maxPendingNonCritical) {
                        if (isMetric) {
                            droppedMetricsCount.incrementAndGet()
                        } else {
                            droppedNonCriticalCount.incrementAndGet()
                        }
                        publishHealthLocked(
                            degradedOverride = true,
                            reasonOverride = degradeReason ?: "queue_overload",
                        )
                        return StructuredAppendResult(
                            accepted = false,
                            droppedByOverload = true,
                            sourceSeqGapDetected = gapDetected,
                            expectedSourceSeq = expectedSeq,
                        )
                    }
                    pendingNonCritical.incrementAndGet()
                    reservedNonCritical = true
                }

                if (clean.eventId.isNotBlank()) {
                    seenEventIds.add(clean.eventId)
                    while (seenEventIds.size > MAX_SEEN_EVENT_IDS) {
                        val first = seenEventIds.firstOrNull() ?: break
                        seenEventIds.remove(first)
                    }
                }

                if (clean.sourceSeq != null && scopeKey != null) {
                    lastSourceSeqByScope.remove(scopeKey)
                    lastSourceSeqByScope[scopeKey] = clean.sourceSeq
                    while (lastSourceSeqByScope.size > MAX_SOURCE_SEQ_SCOPES) {
                        val eldest = lastSourceSeqByScope.keys.firstOrNull() ?: break
                        lastSourceSeqByScope.remove(eldest)
                    }
                }

                val assigned = clean.seq ?: nextSeq.incrementAndGet()
                if (assigned > nextSeq.get()) {
                    nextSeq.set(assigned)
                }
                stamped = clean.copy(seq = assigned)

                if (stamped.critical) {
                    if (criticalRing.size >= criticalRingCapacity) {
                        criticalRing.removeFirst()
                    }
                    criticalRing.addLast(stamped)
                }
                if (structuredRing.size >= inMemoryRingCapacity) {
                    structuredRing.removeFirst()
                }
                structuredRing.addLast(stamped)
            }

            _liveStructuredEvents.tryEmit(stamped)

            val persistedToDb = withContext(writerLane) {
                synchronized(backendLock) {
                    try {
                        if (!ensureInitializedLocked()) return@withContext false
                        val structuredBackend = backend as? StructuredSqliteLogBackend ?: return@withContext false
                        structuredBackend.insertStructuredBatch(listOf(stamped))
                        structuredWritesSincePruneCheck += 1
                        if (structuredWritesSincePruneCheck >= effectivePruneCheckInterval) {
                            structuredWritesSincePruneCheck = 0
                            if (structuredBackend.countStructured().toLong() > pruneTriggerThreshold) {
                                structuredBackend.pruneStructuredBeyond(maxPersistedRows)
                            }
                        }
                        true
                    } catch (t: Throwable) {
                        rethrowFatalOrCancellation(t)
                        markDegraded("sqlite_structured_write_failed:${t::class.simpleName}:${t.message.orEmpty()}")
                        false
                    }
                }
            }

            return StructuredAppendResult(
                accepted = true,
                degradedToMemory = !persistedToDb && backendDegraded,
                sourceSeqGapDetected = gapDetected,
                expectedSourceSeq = expectedSeq,
                assignedSeq = stamped.seq,
            )
        } finally {
            // 外层 finally 归还配额：即便协程在进入 writerLane 前被取消，也绝不泄漏 pendingNonCritical 名额
            if (reservedNonCritical) {
                pendingNonCritical.updateAndGet { (it - 1).coerceAtLeast(0) }
            }
        }
    }

    /** 持久化最新权威快照；写盘失败安全降级至内存表，绝不阻塞主流程，且严格按 snapshotRevision 防倒退。 */
    suspend fun saveSnapshot(snapshot: AuthoritativeRunSnapshot) {
        val key = snapshot.executionId?.takeIf { it.isNotBlank() } ?: "app:${snapshot.appSessionId}"
        val accepted = synchronized(ringLock) {
            val existing = memorySnapshots[key]
            if (existing != null && snapshot.snapshotRevision < existing.snapshotRevision) {
                false
            } else {
                memorySnapshots.remove(key)
                memorySnapshots[key] = snapshot
                while (memorySnapshots.size > MAX_MEMORY_SNAPSHOTS) {
                    val eldest = memorySnapshots.keys.firstOrNull() ?: break
                    memorySnapshots.remove(eldest)
                }
                true
            }
        }
        if (!accepted) return
        withContext(writerLane) {
            val superseded = synchronized(ringLock) {
                val latest = memorySnapshots[key]
                latest != null && snapshot.snapshotRevision < latest.snapshotRevision
            }
            if (superseded) return@withContext
            synchronized(backendLock) {
                if (!ensureInitializedLocked()) return@withContext
                val structuredBackend = backend as? StructuredSqliteLogBackend ?: return@withContext
                try {
                    structuredBackend.upsertSessionSnapshot(snapshot)
                    if (snapshot.sessionPhase !in UNCLOSED_PHASES) {
                        structuredBackend.pruneClosedSnapshotsBeyond(effectiveMaxClosedSnapshots)
                    }
                } catch (t: Throwable) {
                    rethrowFatalOrCancellation(t)
                    markDegraded("sqlite_snapshot_write_failed:${t::class.simpleName}:${t.message.orEmpty()}")
                }
            }
        }
    }

    /**
     * 冷启恢复：扫描上一进程遗留的未闭合会话并写入 `INTERRUPTED`（保留最后可靠状态，绝不自动续跑）。
     */
    suspend fun markUnclosedSessionsInterrupted(
        currentAppSessionId: String = this.appSessionId,
        aggregator: RunProgressAggregator = RunProgressAggregator(currentAppSessionId),
        nowEpochMs: Long = System.currentTimeMillis(),
        wallTime: String = Instant.ofEpochMilli(nowEpochMs).toString(),
    ): List<AuthoritativeRunSnapshot> = withContext(writerLane) {
        val marked = mutableListOf<AuthoritativeRunSnapshot>()
        val memoryUpdates = mutableListOf<Pair<AuthoritativeRunSnapshot, StructuredLogEvent>>()
        synchronized(backendLock) {
            if (!ensureInitializedLocked()) return@withContext emptyList()
            val structuredBackend = backend as? StructuredSqliteLogBackend ?: return@withContext emptyList()
            val unclosed = try {
                structuredBackend.queryUnclosedSessionSnapshots(excludeAppSessionId = currentAppSessionId)
            } catch (t: Throwable) {
                rethrowFatalOrCancellation(t)
                markDegraded("sqlite_recovery_query_failed:${t::class.simpleName}:${t.message.orEmpty()}")
                return@withContext emptyList()
            }
            for (stale in unclosed) {
                val interrupted = aggregator.markInterrupted(
                    previousSnapshot = stale,
                    detectedAtEpochMs = nowEpochMs,
                    wallTime = wallTime,
                )
                marked += interrupted
                val event = StructuredLogEvent(
                    appSessionId = interrupted.appSessionId,
                    attemptId = interrupted.attemptId,
                    executionId = interrupted.executionId,
                    eventId = "interrupted-${interrupted.executionId ?: interrupted.appSessionId}-$nowEpochMs",
                    source = "logging",
                    wallTime = wallTime,
                    wallTimeEpochMs = nowEpochMs,
                    stage = "session",
                    event = "session_interrupted",
                    outcome = EventOutcome.INTERRUPTED,
                    errorCode = ObservabilityErrorCode.PROCESS_INTERRUPTED,
                    evidence = mapOf(
                        "previousPhase" to stale.sessionPhase.name,
                        "settledCount" to stale.queueSummary.settledCount.toString(),
                        "plannedCount" to stale.queueSummary.planned.toString(),
                    ),
                    critical = true,
                )
                try {
                    structuredBackend.upsertSessionSnapshot(interrupted)
                    structuredBackend.insertStructuredBatch(listOf(event))
                    structuredWritesSincePruneCheck += 1
                    if (structuredWritesSincePruneCheck >= effectivePruneCheckInterval) {
                        structuredWritesSincePruneCheck = 0
                        if (structuredBackend.countStructured().toLong() > pruneTriggerThreshold) {
                            structuredBackend.pruneStructuredBeyond(maxPersistedRows)
                        }
                    }
                } catch (t: Throwable) {
                    rethrowFatalOrCancellation(t)
                    markDegraded("sqlite_recovery_write_failed:${t::class.simpleName}:${t.message.orEmpty()}")
                }
                memoryUpdates += interrupted to event
            }
            if (!backendDegraded) {
                try {
                    structuredBackend.pruneClosedSnapshotsBeyond(effectiveMaxClosedSnapshots)
                } catch (t: Throwable) {
                    rethrowFatalOrCancellation(t)
                    markDegraded("sqlite_recovery_prune_failed:${t::class.simpleName}:${t.message.orEmpty()}")
                }
            }
        }
        if (memoryUpdates.isNotEmpty()) {
            synchronized(ringLock) {
                for ((interrupted, event) in memoryUpdates) {
                    val key = interrupted.executionId ?: "app:${interrupted.appSessionId}"
                    val existing = memorySnapshots[key]
                    if (existing == null || interrupted.snapshotRevision >= existing.snapshotRevision) {
                        memorySnapshots.remove(key)
                        memorySnapshots[key] = interrupted
                    }
                    if (criticalRing.size >= criticalRingCapacity) criticalRing.removeFirst()
                    criticalRing.addLast(event)
                }
            }
        }
        marked
    }

    /** 派发配置快照时支持传入稳定 `taskInstanceId`，不再强制按 `taskName` 覆盖同名多实例。 */
    suspend fun recordDispatchedStamp(
        stamp: PiRunConfigStamp,
        timestampEpochMs: Long = System.currentTimeMillis(),
        taskInstanceId: String? = null,
    ): LogEvent {
        val effectiveTaskId = taskInstanceId?.takeIf { it.isNotBlank() } ?: stamp.taskName
        val event = LogEvent(
            timestampEpochMs = timestampEpochMs,
            sessionId = stamp.sessionId,
            taskId = effectiveTaskId,
            module = MODULE_CONFIG_DISPATCH,
            level = LogLevel.INFO,
            message = "Dispatched PI V2 override entry=${stamp.entryNode} hash=${stamp.configHash}",
            configHash = stamp.configHash,
            extraJson = LogRedactor.redactText(stamp.canonicalOverrideJson),
        )
        append(event)
        appendStructured(
            StructuredLogEvent(
                appSessionId = appSessionId,
                executionId = stamp.sessionId.takeIf { it.isNotBlank() },
                taskInstanceId = effectiveTaskId,
                eventId = "cfg-dispatch-${stamp.sessionId}-$effectiveTaskId-${stamp.configHash}-$timestampEpochMs",
                source = MODULE_CONFIG_DISPATCH,
                wallTime = Instant.ofEpochMilli(timestampEpochMs).toString(),
                wallTimeEpochMs = timestampEpochMs,
                stage = "config",
                event = "config_dispatched",
                outcome = EventOutcome.STARTED,
                configHash = stamp.configHash,
                evidence = mapOf(
                    "entryNode" to stamp.entryNode,
                    "taskName" to stamp.taskName,
                ),
            ),
        )
        return event
    }

    suspend fun recordVerifiedConfigAck(
        stamp: PiRunConfigStamp,
        ack: PiConfigAck,
        timestampEpochMs: Long = System.currentTimeMillis(),
        taskInstanceId: String? = null,
    ): LogEvent {
        PiPipelineDeepMerger.verifyAckOrThrow(stamp, ack)
        val effectiveTaskId = taskInstanceId?.takeIf { it.isNotBlank() } ?: stamp.taskName
        val ackEvent = LogEvent(
            timestampEpochMs = timestampEpochMs,
            sessionId = stamp.sessionId,
            taskId = effectiveTaskId,
            module = MODULE_CONFIG_ACK,
            level = LogLevel.INFO,
            message = "Verified PI V2 ConfigAck hash=${ack.appliedConfigHash} summary=${ack.appliedSummary}",
            configHash = ack.appliedConfigHash,
        )
        append(ackEvent)
        appendStructured(
            StructuredLogEvent(
                appSessionId = appSessionId,
                executionId = stamp.sessionId.takeIf { it.isNotBlank() },
                taskInstanceId = effectiveTaskId,
                eventId = "cfg-ack-${stamp.sessionId}-$effectiveTaskId-${ack.appliedConfigHash}-$timestampEpochMs",
                source = MODULE_CONFIG_ACK,
                wallTime = Instant.ofEpochMilli(timestampEpochMs).toString(),
                wallTimeEpochMs = timestampEpochMs,
                stage = "config",
                event = "config_ack_verified",
                outcome = EventOutcome.SUCCEEDED,
                configHash = ack.appliedConfigHash,
                evidence = mapOf(
                    "taskName" to ack.taskName,
                    "appliedSummary" to ack.appliedSummary,
                ),
            ),
        )
        return ackEvent
    }

    fun recentInMemorySnapshot(): List<LogEvent> = synchronized(ringLock) {
        recentRing.toList()
    }

    /** 返回内存中的关键事件与近期结构化事件并集（按 seq 排序，供降级状态下的时间线与导出兜底）。 */
    fun recentStructuredInMemorySnapshot(): List<StructuredLogEvent> = synchronized(ringLock) {
        val merged = LinkedHashMap<String, StructuredLogEvent>()
        for (e in criticalRing) merged[e.eventId] = e
        for (e in structuredRing) merged[e.eventId] = e
        merged.values.sortedWith(compareBy<StructuredLogEvent> { it.seq ?: Long.MAX_VALUE }.thenBy { it.wallTimeEpochMs ?: 0L })
    }

    suspend fun query(filter: LogQueryFilter): List<LogEvent> = withContext(writerLane) {
        val dbRows = synchronized(backendLock) {
            if (!ensureInitializedLocked()) {
                null
            } else {
                try {
                    backend.query(filter)
                } catch (t: Throwable) {
                    rethrowFatalOrCancellation(t)
                    markDegraded("sqlite_query_failed:${t::class.simpleName}:${t.message.orEmpty()}")
                    null
                }
            }
        }
        dbRows ?: recentInMemorySnapshot()
            .filter { filter.sessionId == null || it.sessionId == filter.sessionId }
            .filter { filter.taskId == null || it.taskId == filter.taskId }
            .filter { it.level.severity >= filter.minLevel.severity }
            .take(filter.limit.coerceIn(1, 5_000))
    }

    /**
     * 查询统一结构化事件；DB 降级时回落有界内存环（保关键事件）；
     * `includeLegacyFallback = true` 时兼容读取旧版 v1 `run_logs` 并转为 `schemaVersion = 1` 投影。
     */
    suspend fun queryStructured(
        filter: StructuredEventFilter = StructuredEventFilter(),
        includeLegacyFallback: Boolean = true,
    ): List<StructuredLogEvent> = withContext(writerLane) {
        val dbRows = synchronized(backendLock) {
            val dbReady = ensureInitializedLocked()
            val structuredBackend = backend as? StructuredSqliteLogBackend
            if (!dbReady || structuredBackend == null) {
                return@synchronized null
            }
            val primary = try {
                structuredBackend.queryStructured(filter)
            } catch (t: Throwable) {
                rethrowFatalOrCancellation(t)
                markDegraded("sqlite_structured_query_failed:${t::class.simpleName}:${t.message.orEmpty()}")
                return@synchronized null
            }
            if (primary.isNotEmpty() || !includeLegacyFallback) {
                return@synchronized primary
            }
            // 兼容旧版 petit_runs.db（仅有 v1 `run_logs` 记录而无 v2 `structured_events`）
            val legacyRows = try {
                backend.query(
                    LogQueryFilter(
                        sessionId = filter.executionId,
                        fromEpochMs = filter.fromEpochMs,
                        toEpochMs = filter.toEpochMs,
                        limit = filter.limit,
                        offset = filter.offset,
                    ),
                )
            } catch (t: Throwable) {
                rethrowFatalOrCancellation(t)
                markDegraded("sqlite_legacy_query_failed:${t::class.simpleName}:${t.message.orEmpty()}")
                return@synchronized null
            }
            legacyRows.map(LogSqlSchema::legacyLogEventToStructured)
        }
        dbRows ?: filterInMemoryStructured(filter)
    }

    suspend fun queryLatestSnapshot(
        executionId: String? = null,
        onlyFailed: Boolean = false,
    ): AuthoritativeRunSnapshot? = withContext(writerLane) {
        val dbSnapshot = synchronized(backendLock) {
            if (ensureInitializedLocked()) {
                val structuredBackend = backend as? StructuredSqliteLogBackend
                if (structuredBackend != null) {
                    try {
                        structuredBackend.queryLatestSnapshot(executionId = executionId, onlyFailed = onlyFailed)
                    } catch (t: Throwable) {
                        rethrowFatalOrCancellation(t)
                        markDegraded("sqlite_snapshot_query_failed:${t::class.simpleName}:${t.message.orEmpty()}")
                        null
                    }
                } else {
                    null
                }
            } else {
                null
            }
        }
        val memSnapshot = synchronized(ringLock) {
            memorySnapshots.values
                .asSequence()
                .filter { executionId.isNullOrBlank() || it.executionId == executionId }
                .filter {
                    !onlyFailed || it.sessionOutcome in setOf(
                        SessionOutcome.FAILED,
                        SessionOutcome.COMPLETED_WITH_FAILURES,
                        SessionOutcome.NOT_RUN,
                        SessionOutcome.INTERRUPTED,
                    )
                }
                .maxWithOrNull(compareBy<AuthoritativeRunSnapshot> { it.updatedAtEpochMs }.thenBy { it.snapshotRevision })
        }
        when {
            dbSnapshot == null -> memSnapshot
            memSnapshot == null -> dbSnapshot
            // 同会话按 snapshotRevision 比新旧；跨会话写盘降级时（如 Run 2 仅保留在内存）按更新时间取最新会话
            dbSnapshot.executionId == memSnapshot.executionId -> {
                if (memSnapshot.snapshotRevision >= dbSnapshot.snapshotRevision) memSnapshot else dbSnapshot
            }
            memSnapshot.updatedAtEpochMs > dbSnapshot.updatedAtEpochMs -> memSnapshot
            else -> dbSnapshot
        }
    }

    suspend fun totalPersistedCount(): Int = withContext(writerLane) {
        synchronized(backendLock) {
            if (!ensureInitializedLocked()) return@withContext 0
            try {
                backend.countAll()
            } catch (t: Throwable) {
                rethrowFatalOrCancellation(t)
                markDegraded("sqlite_count_failed:${t::class.simpleName}:${t.message.orEmpty()}")
                0
            }
        }
    }

    suspend fun exportDiagnosticZip(
        sessionId: String,
        stamps: List<PiRunConfigStamp>,
        outputZipFile: File,
    ): File = withContext(writerLane) {
        val dbEvents = synchronized(backendLock) {
            if (!ensureInitializedLocked()) {
                null
            } else {
                try {
                    backend.query(LogQueryFilter(sessionId = sessionId, limit = 5_000))
                } catch (t: Throwable) {
                    rethrowFatalOrCancellation(t)
                    markDegraded("sqlite_export_query_failed:${t::class.simpleName}")
                    null
                }
            }
        }
        val events = dbEvents ?: recentInMemorySnapshot().filter { it.sessionId == sessionId }
        // ZIP 文件写盘放在 backendLock 锁外，避免磁盘慢写阻塞并发 close() 或其他 DB 同步段
        outputZipFile.parentFile?.mkdirs()
        ZipOutputStream(BufferedOutputStream(FileOutputStream(outputZipFile))).use { zos ->
            zos.putNextEntry(ZipEntry("active_pi_overrides.json"))
            val stampsJson = jsonLineCodec.encodeToString(
                kotlinx.serialization.builtins.ListSerializer(PiRunConfigStamp.serializer()),
                stamps,
            )
            zos.write(LogRedactor.redactText(stampsJson).toByteArray(StandardCharsets.UTF_8))
            zos.closeEntry()

            zos.putNextEntry(ZipEntry("events.jsonl"))
            for (rawEvent in events) {
                val clean = LogRedactor.redactEvent(rawEvent)
                val line = jsonLineCodec.encodeToString(LogEvent.serializer(), clean) + "\n"
                zos.write(line.toByteArray(StandardCharsets.UTF_8))
            }
            zos.closeEntry()
        }
        outputZipFile
    }

    private fun filterInMemoryStructured(filter: StructuredEventFilter): List<StructuredLogEvent> =
        recentStructuredInMemorySnapshot()
            .asSequence()
            .filter { filter.appSessionId.isNullOrBlank() || it.appSessionId == filter.appSessionId }
            .filter { filter.executionId.isNullOrBlank() || it.executionId == filter.executionId }
            .filter { filter.taskInstanceId.isNullOrBlank() || it.taskInstanceId == filter.taskInstanceId }
            .filter { filter.stage.isNullOrBlank() || it.stage == filter.stage }
            .filter { filter.errorCode.isNullOrBlank() || it.errorCode == filter.errorCode }
            .filter { !filter.onlyCritical || it.critical }
            .filter { filter.fromEpochMs == null || (it.wallTimeEpochMs ?: Long.MIN_VALUE) >= filter.fromEpochMs }
            .filter { filter.toEpochMs == null || (it.wallTimeEpochMs ?: Long.MAX_VALUE) <= filter.toEpochMs }
            .drop(filter.offset.coerceAtLeast(0))
            .take(filter.limit.coerceIn(1, 5_000))
            .toList()

    private fun markDegraded(reason: String) {
        backendDegraded = true
        if (degradeReason == null) {
            degradeReason = reason
        }
        synchronized(ringLock) {
            publishHealthLocked(degradedOverride = true, reasonOverride = degradeReason)
        }
    }

    private fun publishHealthLocked(degradedOverride: Boolean, reasonOverride: String?) {
        val metricsDropped = droppedMetricsCount.get()
        val nonCritDropped = droppedNonCriticalCount.get()
        val isDegraded = degradedOverride || backendDegraded || metricsDropped > 0L || nonCritDropped > 0L
        _health.value = DiagnosticsHealth(
            degraded = isDegraded,
            incompleteNoticeKey = if (isDegraded) "obs_warn_diagnostics_incomplete" else null,
            droppedMetricsCount = metricsDropped,
            droppedNonCriticalCount = nonCritDropped,
            degradeReason = reasonOverride ?: degradeReason,
        )
    }

    /**
     * 空闲阶段执行 `PRAGMA wal_checkpoint(TRUNCATE)` 回收 WAL 磁盘空间。
     *
     * 安全边界：
     * - 未建库（`!schemaReady`）、已关闭或已降级时直接返回 `false`，绝不反向开库；
     * - 仅重抛 `CancellationException`/`Error`，普通异常吞掉并返回 `false`，严禁调用 [markDegraded] 误伤健康存储。
     */
    suspend fun checkpointWalOnIdle(): Boolean {
        if (closed || backendDegraded || !schemaReady) return false
        return withContext(writerLane) {
            synchronized(backendLock) {
                if (closed || backendDegraded || !schemaReady) return@withContext false
                val structuredBackend = backend as? StructuredSqliteLogBackend ?: return@withContext false
                try {
                    structuredBackend.checkpointWalTruncate()
                } catch (t: Throwable) {
                    rethrowFatalOrCancellation(t)
                    false
                }
            }
        }
    }

    override fun close() {
        synchronized(backendLock) {
            if (closed) return
            closed = true
            try {
                backend.close()
            } catch (t: Throwable) {
                rethrowFatalOrCancellation(t)
            }
        }
    }

    companion object {
        const val MODULE_CONFIG_DISPATCH: String = "pi.config.dispatch"
        const val MODULE_CONFIG_ACK: String = "pi.config.ack"
        const val DEFAULT_PRUNE_CHECK_INTERVAL: Int = 256
        const val DEFAULT_PRUNE_HYSTERESIS_ROWS: Int = 1_000
        const val DEFAULT_MAX_CLOSED_SNAPSHOTS: Int = 100
        private const val HYSTERESIS_ENABLE_MIN_ROWS: Int = 1_024
        private const val MAX_SEEN_EVENT_IDS: Int = 4_096
        private const val MAX_SOURCE_SEQ_SCOPES: Int = 2_048
        private const val MAX_MEMORY_SNAPSHOTS: Int = 64

        private val UNCLOSED_PHASES: Set<SessionLifecyclePhase> = setOf(
            SessionLifecyclePhase.PREPARING,
            SessionLifecyclePhase.RUNNING,
            SessionLifecyclePhase.STOPPING,
        )

        /** 生产级行数阈值（>= 1024）启用 256 行检查步长降写放大；小阈值单测保持每行即时裁剪语义。 */
        fun defaultPruneCheckInterval(maxPersistedRows: Int): Int =
            if (maxPersistedRows >= HYSTERESIS_ENABLE_MIN_ROWS) DEFAULT_PRUNE_CHECK_INTERVAL else 1

        /** 生产级行数阈值（>= 1024）启用 1000 行迟滞带防每批抖动；小阈值单测保持精确上限。 */
        fun defaultPruneHysteresisRows(maxPersistedRows: Int): Int =
            if (maxPersistedRows >= HYSTERESIS_ENABLE_MIN_ROWS) DEFAULT_PRUNE_HYSTERESIS_ROWS else 0
    }
}
