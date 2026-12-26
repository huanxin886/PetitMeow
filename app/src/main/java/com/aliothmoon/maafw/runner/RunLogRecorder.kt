package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.i18n.UiText
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.CurrentTaskProgress
import io.github.huanxin886.petitmeow.core.logging.DiagnosticsHealth
import io.github.huanxin886.petitmeow.core.logging.DisplaySnapshotSummary
import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.OBSERVABILITY_SCHEMA_VERSION
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_EVENT_ROUND_METRICS
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import io.github.huanxin886.petitmeow.core.logging.PlannedTaskSpec
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.StopSource
import io.github.huanxin886.petitmeow.core.logging.StructuredLogEvent
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus
import io.github.huanxin886.petitmeow.core.logging.TraceContext
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.filter
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import timber.log.Timber
import java.time.Instant
import java.time.OffsetDateTime
import java.time.ZoneId
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.ConcurrentLinkedQueue
import java.util.concurrent.atomic.AtomicLong

/**
 * 运行日志的唯一产地：合成展示行、归并权威进度快照、落盘 JSONL/SQLite。
 *
 * 架构红线（RUN_OBSERVABILITY.md §2）：
 * 1. 只接收控制端已判定的事实，绝不从外层框架日志回调或已渲染文本反推业务成功；
 * 2. 所有展示面（任务页/悬浮窗/通知/诊断报告/导出）共享同一 [authoritativeSnapshot] 的 `snapshotRevision`；
 * 3. 会话文件或 SQLite 写盘异常时降级到有界内存摘要并标“诊断记录不完整”，绝不抛出或阻塞停机。
 */
class RunLogRecorder(
    focusDispatcher: FocusDispatcher,
    private val store: RunSessionLogStore,
    /** [UiText] → 成品文本；写入那一刻的语言被冻进文件，取舍见 [RunSessionRecord.Line] */
    private val renderText: (UiText) -> String,
    /** 只有调试模式才把 details_json 一起落盘：它占掉文件的绝大部分体积 */
    private val includeDetails: () -> Boolean,
    private val scope: CoroutineScope,
    /** 条目时间戳与 agent 洪泛滑窗都按它算；测试要能把 agent 行错开，否则一串就踩中洪泛阈值 */
    private val clock: () -> Long = System::currentTimeMillis,
    /** 默认单档环形缓冲上限；保持与 [RUN_LOG_CAPACITY] 一致以兼容既有调用与单测 */
    private val maxCapacity: Int = RUN_LOG_CAPACITY,
    /** 调试模式（[includeDetails] 为真）下的单档缓冲上限；未改 DI 接线即可自动扩容 */
    private val debugMaxCapacity: Int = DEBUG_RUN_LOG_CAPACITY,
    /** 跨展示面共享的权威进度归并器；未注入时按进程会话默认创建 */
    private val progressAggregator: RunProgressAggregator = RunProgressAggregator(
        appSessionId = "app-${clock()}",
        clock = clock,
    ),
    /** 可选单写者 SQLite 结构化存储；未注入或故障时安全降级内存摘要 */
    private val structuredStore: SingleWriterLogStore? = null,
    private val logVisibility: StateFlow<RunLogVisibility> = MutableStateFlow(RunLogVisibility()),
) : RunJournal {

    private val _runLog = MutableStateFlow(RunLogSnapshot.EMPTY)
    val runLog: StateFlow<RunLogSnapshot> = _runLog.asStateFlow()

    /** 全展示面订阅的唯一不可变权威进度与终态快照（带单调 snapshotRevision）。 */
    val authoritativeSnapshot: StateFlow<AuthoritativeRunSnapshot> = progressAggregator.snapshot

    val aggregator: RunProgressAggregator get() = progressAggregator

    /**
     * 最近一条用户可见正文；合成当下就更新，不等屏上那份攒批
     *
     * Live Update 走 [liveUpdateStatus]：focus / 节点名 压过这一档
     */
    private val _lastUserFacing = MutableStateFlow<String?>(null)
    val lastUserFacing: StateFlow<String?> = _lastUserFacing.asStateFlow()

    private val _lastFocus = MutableStateFlow<String?>(null)
    private val recentAgentFocus = LatestVisibleLog()
    private val recentDisplay = LatestVisibleLog()
    private val _lastPipelineNode = MutableStateFlow<String?>(null)
    private val _liveUpdateStatus = MutableStateFlow<String?>(null)
    val liveUpdateStatus: StateFlow<String?> = _liveUpdateStatus.asStateFlow()

    private val composerLock = Any()
    private val composer = RunLogComposer()
    private val nextId = AtomicLong(0L)
    private val sourceSeq = AtomicLong(0L)

    private data class LineMetadata(
        val taskInstanceId: String? = null,
        val taskAttempt: Int? = null,
        val errorCode: String? = null,
        val causeEventId: String? = null,
        val outcome: String? = null,
        val roundIndex: Int? = null,
        val opStage: String? = null,
    )

    private class Session(
        /** 开会话时从 [RunPlan] 冻下来——运行中用户改了资源不该影响这一轮的正文 */
        val resourceLabel: String?,
        val resourceBundleCount: Int,
        val taskInstanceIds: List<String>,
        val writer: RunSessionWriter?,
        initialTraceContext: TraceContext,
    ) {
        val pending = ConcurrentLinkedQueue<RunSessionRecord.Line>()
        /** 信号驱动落盘通道：无新日志时彻底挂起零定时唤醒 */
        val diskDirty = Channel<Unit>(Channel.CONFLATED)
        /** 错误行即时刷盘通道：立即打断 350ms 合并窗，防止异常崩溃丢尾日志 */
        val urgentFlush = Channel<Unit>(Channel.CONFLATED)
        val drained = CompletableDeferred<Unit>()
        var flushLoop: Job? = null
        @Volatile
        var activeTraceContext: TraceContext = initialTraceContext
    }

    private val sessions = ConcurrentHashMap<String, Session>()

    /** 只有最近一轮上屏、进通知栏 */
    @Volatile
    private var latestExecutionId: String? = null

    private val fileLock = Mutex()

    /**
     * 屏上那份的环形缓冲，进度行与原始行各一个、各自限额；[note] 与合成协程两边都写，靠 [uiLock] 串起来
     *
     * 分开是因为 agent 输出能一秒几十行，共用一个窗口时更早的进度行会被它们挤出去
     *
     * 不逐条改 [_runLog]：那要按条复制整份列表，识别期一秒几十条就是在刷垃圾
     */
    private val progressBuffer = ArrayDeque<RunLogEntry>(maxCapacity.coerceAtLeast(1))
    private val rawBuffer = ArrayDeque<RunLogEntry>(maxCapacity.coerceAtLeast(1))

    private fun activeCapacity(): Int =
        (if (includeDetails()) maxOf(maxCapacity, debugMaxCapacity) else maxCapacity).coerceAtLeast(1)

    /** 原始行因限额丢掉的条数，「全部」档据此提示 */
    private var omittedRaw = 0L
    private val uiLock = Any()
    private val uiDirty = Channel<Unit>(Channel.CONFLATED)

    init {
        scope.launch { logVisibility.collect { refreshLiveStatus() } }
        scope.launch {
            focusDispatcher.recording
                .filter {
                    val event = it.event
                    event !is RunnerEvent.Focus || FocusChannel.Log in event.focus.channels
                }
                .collect { envelope ->
                    try {
                        record(envelope)
                    } catch (e: CancellationException) {
                        throw e
                    } catch (t: Throwable) {
                        Timber.e(t, "RunLogRecorder failed to record event: %s", envelope.event::class.java.simpleName)
                    }
                }
        }
        // 先发后等：第一条即时可见，随后那串攒成一次。等待期间来的由 CONFLATED 留到下一轮
        scope.launch {
            while (true) {
                uiDirty.receive()
                publishBuffered()
                delay(FLUSH_INTERVAL_MS)
            }
        }
        structuredStore?.let { store ->
            scope.launch {
                store.health.collect { storeHealth ->
                    if (storeHealth.degraded) {
                        progressAggregator.updateDiagnosticsHealth(storeHealth)
                    }
                }
            }
        }
    }

    /** 只清屏上这份，不动已落盘的历史——用户按的是「清空」不是「删记录」 */
    fun clear() {
        synchronized(composerLock) {
            composer.reset()
        }
        synchronized(uiLock) {
            progressBuffer.clear()
            rawBuffer.clear()
            omittedRaw = 0
        }
        _runLog.value = RunLogSnapshot.EMPTY
        // FGS 状态跟这一轮走，begin 才换句子
    }

    /**
     * 开一轮的会话文件并初始化权威进度快照（按稳定 `taskInstanceId` 隔离同名多实例）。
     */
    override suspend fun begin(plan: RunPlan, executionId: String) {
        // 先换 latestExecutionId 再清：上一轮晚到的事件从此不算当前轮，不会再上屏
        latestExecutionId = executionId
        clear()
        resetLiveStatus()

        val nowMs = clock()
        val plannedSpecs = plan.tasks.mapIndexed { idx, task ->
            val instanceId = task.taskInstanceId.trim().ifEmpty { "${task.taskName}#${idx + 1}" }
            PlannedTaskSpec(
                taskInstanceId = instanceId,
                taskName = task.taskName,
                label = task.label.ifBlank { task.taskName },
                requiresWorldReady = task.requiresWorldReady,
                providesWorldReady = task.providesWorldReady,
            )
        }
        val skippedSpecs = plan.skippedTasks.mapIndexed { idx, skipped ->
            PlannedTaskSpec(
                taskInstanceId = "skipped-${idx + 1}",
                taskName = skipped.label,
                label = skipped.label,
            )
        }
        val snapshot = progressAggregator.beginRun(
            executionId = executionId,
            plannedTasks = plannedSpecs,
            skippedTasks = skippedSpecs,
            startedAtEpochMs = nowMs,
        )
        val instanceIds = snapshot.tasks.take(plan.tasks.size).map { it.taskInstanceId }

        val runTraceId = TraceContext.sanitizeTraceId(plan.traceId) ?: TraceContext.generateTraceId()
        val runSpanId = TraceContext.sanitizeSpanId(plan.spanId) ?: TraceContext.generateSpanId()
        val writer = store.open(
            startedAt = nowMs,
            tasks = plan.tasks.map { it.taskName },
            schemaVersion = OBSERVABILITY_SCHEMA_VERSION,
            appSessionId = progressAggregator.appSessionId,
            executionId = executionId,
            taskInstanceIds = instanceIds,
            traceId = runTraceId,
            spanId = runSpanId,
        )
        if (writer == null) {
            markLocalStorageDegraded("session_log_open_failed")
        }
        val session = Session(
            resourceLabel = plan.resource.label,
            resourceBundleCount = plan.resourceBundlePaths().size,
            taskInstanceIds = instanceIds,
            writer = writer,
            initialTraceContext = TraceContext(
                appSessionId = progressAggregator.appSessionId,
                executionId = executionId,
                traceId = runTraceId,
                spanId = runSpanId,
            ),
        )
        sessions[executionId] = session

        persistSnapshotAsync(snapshot)
        recordStructuredFact(
            StructuredLogEvent(
                appSessionId = progressAggregator.appSessionId,
                executionId = executionId,
                eventId = "rec-begin-$executionId-$nowMs",
                source = "recorder",
                sourceSeq = sourceSeq.incrementAndGet(),
                wallTime = formatWallTime(nowMs),
                wallTimeEpochMs = nowMs,
                stage = "session",
                event = "session_started",
                outcome = EventOutcome.STARTED,
                evidence = mapOf(
                    "plannedTaskCount" to plannedSpecs.size.toString(),
                    "skippedTaskCount" to skippedSpecs.size.toString(),
                ),
                critical = true,
            ),
        )

        if (writer == null) return
        // 事件驱动合并落盘：无新日志永久挂起零唤醒；常规日志合并 350ms 批量刷盘；错误行立即打断合并窗刷盘
        session.flushLoop = scope.launch(MaaDispatchers.IO) {
            while (isActive) {
                session.diskDirty.receive()
                if (session.urgentFlush.tryReceive().isFailure) {
                    withTimeoutOrNull(DISK_FLUSH_INTERVAL_MS) {
                        session.urgentFlush.receive()
                    }
                }
                // 吞掉合并窗内叠加的脏信号，避免紧接着空跑一轮
                session.diskDirty.tryReceive()
                flushPending(session)
            }
        }
    }

    /** 看到 Idle 时事件可能还没消费完，等本轮 marker 过了合成协程再写 Footer；落盘失败绝不阻塞停机。 */
    override suspend fun end(executionId: String, reason: RunEndReason) {
        val session = sessions[executionId] ?: return
        if (reason is RunEndReason.NotRun) noteNotRun(executionId, session, reason)
        // NotRun 没进过 Runner，不会有 marker
        if (reason !is RunEndReason.NotRun &&
            withTimeoutOrNull(DRAIN_TIMEOUT_MS) { session.drained.await() } == null
        ) {
            Timber.w("session log drain timed out: %s", executionId)
        }
        // 等过 marker 再记，原因才排在本轮所有事件之后
        ((reason as? RunEndReason.Ran)?.result as? ExecutionResult.Failed)?.let {
            noteFailed(executionId, session, it)
        }

        val endedMs = clock()
        val finalSnapshot = settleSessionEndInAggregator(executionId, reason, endedMs)
        val endedEvent = StructuredLogEvent(
            appSessionId = progressAggregator.appSessionId,
            executionId = executionId,
            eventId = "rec-end-$executionId-$endedMs",
            source = "recorder",
            sourceSeq = sourceSeq.incrementAndGet(),
            wallTime = formatWallTime(endedMs),
            wallTimeEpochMs = endedMs,
            stage = "session",
            event = "session_ended",
            outcome = finalSnapshot.sessionOutcome.toEventOutcome(),
            errorCode = finalSnapshot.primaryFailure?.errorCode,
            causeEventId = finalSnapshot.primaryFailure?.eventId,
            evidence = mapOf(
                "snapshotRevision" to finalSnapshot.snapshotRevision.toString(),
                "stopSource" to finalSnapshot.stopSource.name,
                "settledCount" to finalSnapshot.queueSummary.settledCount.toString(),
                "plannedCount" to finalSnapshot.queueSummary.planned.toString(),
            ),
            critical = true,
        )

        sessions.remove(executionId)
        val isIdleAfterEnd = sessions.isEmpty()
        structuredStore?.let { targetStore ->
            scope.launch {
                // 合并为单条顺序协程，保证 WAL 截断一定排在终态快照与 session_ended 落库之后，
                // 且仅在本轮移除当下与写入完成后均无其他活跃会话时才触发。
                try {
                    targetStore.saveSnapshot(finalSnapshot)
                } catch (e: CancellationException) {
                    throw e
                } catch (err: Throwable) {
                    Timber.w(err, "persist authoritative snapshot failed")
                }
                try {
                    targetStore.appendStructured(endedEvent, isMetric = false)
                } catch (e: CancellationException) {
                    throw e
                } catch (err: Throwable) {
                    Timber.w(err, "structured log append failed")
                    markLocalStorageDegraded("structured_append_error")
                }
                if (isIdleAfterEnd && sessions.isEmpty()) {
                    try {
                        targetStore.checkpointWalOnIdle()
                    } catch (e: CancellationException) {
                        throw e
                    } catch (err: Throwable) {
                        Timber.w(err, "idle wal checkpoint failed")
                    }
                }
            }
        }
        session.flushLoop?.cancel()
        session.diskDirty.close()
        session.urgentFlush.close()
        val writer = session.writer ?: return
        runCatching {
            fileLock.withLock {
                val records = buildList<RunSessionRecord> {
                    while (true) add(session.pending.poll() ?: break)
                    add(
                        RunSessionRecord.Footer(
                            endedAt = endedMs,
                            outcome = finalSnapshot.sessionOutcome.toSessionOutcome(reason),
                            errorCode = finalSnapshot.primaryFailure?.errorCode,
                            causeEventId = finalSnapshot.primaryFailure?.eventId,
                            snapshotRevision = finalSnapshot.snapshotRevision,
                            stopSource = finalSnapshot.stopSource.takeIf { it != StopSource.NONE }?.name,
                            degraded = finalSnapshot.diagnosticsHealth.degraded.takeIf { it },
                        ),
                    )
                }
                if (!writer.writeChecked(records)) {
                    markLocalStorageDegraded("session_log_footer_write_failed")
                }
                writer.close()
            }
        }.onFailure { err ->
            Timber.w(err, "failed to finalize session log safely: %s", executionId)
            markLocalStorageDegraded("session_log_finalize_error")
        }
    }

    override fun recordStructuredFact(event: StructuredLogEvent, isMetric: Boolean) {
        val targetStore = structuredStore ?: return
        scope.launch {
            runCatching {
                targetStore.appendStructured(event, isMetric = isMetric)
            }.onFailure { err ->
                Timber.w(err, "structured log append failed")
                markLocalStorageDegraded("structured_append_error")
            }
        }
    }

    override fun recordTaskStarted(
        executionId: String,
        taskInstanceId: String,
        taskAttempt: Int,
        configHash: String?,
    ) {
        sessions[executionId]?.let { session ->
            val prev = session.activeTraceContext
            val switched = prev.taskInstanceId != taskInstanceId || prev.taskAttempt != taskAttempt
            val updated = prev.withTask(
                taskName = if (switched) null else prev.taskName,
                taskInstanceId = taskInstanceId,
                taskAttempt = taskAttempt,
            )
            // 进入新任务实例或新重试轮次时清空上一任务的 stage/roundIndex/errorCode，避免跨任务上下文残留
            session.activeTraceContext = if (switched) {
                updated.withStage(opStage = null, roundIndex = TraceContext.UNSET_ROUND_INDEX).withError(null)
            } else {
                updated
            }
        }
        val snap = progressAggregator.onTaskStarted(
            executionId = executionId,
            taskInstanceId = taskInstanceId,
            taskAttempt = taskAttempt,
            configHash = configHash,
            receivedAtEpochMs = clock(),
        )
        persistSnapshotAsync(snap)
    }

    override fun recordTaskSettled(
        executionId: String,
        result: TaskResult,
        stage: String,
        elapsedMs: Long?,
        durationMs: Long?,
        postTimeoutInputEvidenceCount: Int?,
    ) {
        val nowMs = clock()
        val instanceId = result.taskInstanceId.ifBlank { result.taskName }
        val status = result.outcome.toTaskLifecycleStatus()
        val eventId = result.eventId?.takeIf(String::isNotBlank)
            ?: "task-settled-$executionId-$instanceId-${result.taskAttempt}-$nowMs"
        val effectiveErrorCode = when {
            !result.errorCode.isNullOrBlank() -> result.errorCode
            result.outcome == TaskOutcome.RESULT_MISSING -> ObservabilityErrorCode.RESULT_MISSING
            result.outcome == TaskOutcome.BLOCKED -> ObservabilityErrorCode.DEPENDENCY_NOT_READY
            else -> null
        }
        sessions[executionId]?.let { session ->
            session.activeTraceContext = session.activeTraceContext
                .withTask(
                    taskName = result.taskName,
                    taskInstanceId = instanceId,
                    taskAttempt = result.taskAttempt,
                )
                .withError(effectiveErrorCode)
        }
        val snap = progressAggregator.onTaskSettled(
            executionId = executionId,
            taskInstanceId = instanceId,
            taskAttempt = result.taskAttempt,
            status = status,
            eventId = eventId,
            stage = result.lastStage?.takeIf(String::isNotBlank) ?: stage,
            errorCode = effectiveErrorCode,
            causeEventId = result.causeEventId,
            elapsedMs = elapsedMs,
            durationMs = durationMs,
            evidence = result.evidence,
            wallTime = formatWallTime(nowMs),
            postTimeoutInputEvidenceCount = postTimeoutInputEvidenceCount,
            receivedAtEpochMs = nowMs,
        )
        persistSnapshotAsync(snap)
        recordStructuredFact(
            StructuredLogEvent(
                appSessionId = progressAggregator.appSessionId,
                executionId = executionId,
                taskInstanceId = instanceId,
                taskAttempt = result.taskAttempt,
                eventId = eventId,
                // Use dedicated recorder.task source so process-wide sourceSeq never collides with per-run runner sourceSeq.
                source = "recorder.task",
                sourceSeq = sourceSeq.incrementAndGet(),
                wallTime = formatWallTime(nowMs),
                wallTimeEpochMs = nowMs,
                elapsedMs = elapsedMs,
                durationMs = durationMs,
                stage = result.lastStage?.takeIf(String::isNotBlank) ?: stage,
                event = if (status == TaskLifecycleStatus.BLOCKED) "task_blocked" else "task_ended",
                outcome = status.toEventOutcome(),
                errorCode = effectiveErrorCode,
                causeEventId = result.causeEventId,
                displayGeneration = StructuredLogEvent.positiveOrNull(result.displayGeneration),
                evidence = result.evidence,
                critical = status != TaskLifecycleStatus.SUCCEEDED,
            ),
        )
    }

    override fun recordStopRequested(executionId: String, origin: StopOrigin) {
        val snap = progressAggregator.onStopRequested(executionId, origin.toStopSource())
        persistSnapshotAsync(snap)
    }

    override fun updateCurrentTaskProgress(
        executionId: String,
        taskInstanceId: String?,
        progress: CurrentTaskProgress?,
    ) {
        progressAggregator.updateCurrentTaskProgress(executionId, taskInstanceId, progress)
    }

    override fun updateDisplaySummary(summary: DisplaySnapshotSummary) {
        val snap = progressAggregator.updateDisplaySummary(summary)
        persistSnapshotAsync(snap)
    }

    override fun recordAuthFact(
        attemptId: String?,
        stage: String,
        outcome: EventOutcome,
        errorCode: String?,
        nextAction: String?,
        evidence: Map<String, String>,
        eventId: String?,
    ) {
        val nowMs = clock()
        val wall = formatWallTime(nowMs)
        val snap = progressAggregator.recordAuthAttempt(
            attemptId = attemptId,
            stage = stage,
            outcome = outcome,
            errorCode = errorCode,
            nextAction = nextAction,
            evidence = evidence,
            wallTime = wall,
            eventId = eventId,
        )
        persistSnapshotAsync(snap)
        recordStructuredFact(
            StructuredLogEvent(
                appSessionId = progressAggregator.appSessionId,
                attemptId = attemptId,
                executionId = null,
                eventId = eventId ?: "auth-$stage-${sourceSeq.incrementAndGet()}-$nowMs",
                source = "auth",
                sourceSeq = sourceSeq.incrementAndGet(),
                wallTime = wall,
                wallTimeEpochMs = nowMs,
                stage = stage,
                event = "auth_state_changed",
                outcome = outcome,
                errorCode = errorCode,
                evidence = evidence,
                nextAction = nextAction,
                critical = outcome == EventOutcome.FAILED || outcome == EventOutcome.RECOVERED,
            ),
        )
    }

    /**
     * 没跑起来的那句原因，排在 Footer 之前；只有 NOT_RUN 的文件查不出是哪一步拦下的
     *
     * 堆栈放进 detail，与 details_json 不同，不看调试模式：它只在出事时有，一轮至多一条
     */
    private fun noteNotRun(executionId: String, session: Session, reason: RunEndReason.NotRun) {
        val text = reason.reason ?: return
        val ctx = session.activeTraceContext
        publish(
            RunLogEntry(
                id = nextId.incrementAndGet(),
                atMillis = clock(),
                kind = if (reason.cause == NotRunCause.Cancelled) RunLogKind.Warning else RunLogKind.Error,
                text = text,
                detail = reason.error?.stackTraceToString(),
            ),
            session = session,
            current = isCurrent(executionId),
            writeDetail = true,
            metadata = LineMetadata(
                taskInstanceId = ctx.taskInstanceId,
                taskAttempt = ctx.taskAttempt,
                errorCode = if (reason.cause == NotRunCause.Cancelled) ObservabilityErrorCode.USER_CANCELLED else null,
                outcome = EventOutcome.NOT_RUN.name,
            ),
        )
    }

    private fun noteFailed(executionId: String, session: Session, result: ExecutionResult.Failed) {
        val ctx = session.activeTraceContext
        val lastTask = result.taskResults.lastOrNull()
        publish(
            RunLogEntry(
                id = nextId.incrementAndGet(),
                atMillis = clock(),
                kind = RunLogKind.Error,
                text = result.reason,
            ),
            session = session,
            current = isCurrent(executionId),
            metadata = LineMetadata(
                taskInstanceId = ctx.taskInstanceId ?: lastTask?.taskInstanceId?.takeIf(String::isNotBlank),
                taskAttempt = ctx.taskAttempt ?: lastTask?.taskAttempt,
                errorCode = result.errorCode ?: ctx.errorCode,
                causeEventId = result.causeEventId,
                outcome = EventOutcome.FAILED.name,
            ),
        )
    }

    /**
     * 外壳自产的一行：不经过 [RunnerEvent]，不走合成器去重
     * 连续两句相同的警告多半是两处各自报的，丢掉会少现场
     */
    override fun note(executionId: String, level: RunNote, text: UiText) {
        val session = sessions[executionId]
        val ctx = session?.activeTraceContext
        publish(
            RunLogEntry(
                id = nextId.incrementAndGet(),
                atMillis = clock(),
                kind = level.asRunLogKind(),
                text = text,
            ),
            session = session,
            current = isCurrent(executionId),
            metadata = LineMetadata(
                taskInstanceId = ctx?.taskInstanceId,
                taskAttempt = ctx?.taskAttempt,
            ),
        )
    }

    private fun record(envelope: RunnerEventEnvelope) {
        val event = envelope.event
        if (event is RunnerEvent.AgentOutput) {
            val parts = event.splitUserFacing()
            if (parts.size > 1) {
                parts.forEach { record(envelope.copy(event = it)) }
                return
            }
        }
        val session = sessions[envelope.executionId]
        // 先归并已判定的权威事实；外层框架 Callback 绝不参与任务成败判定
        val lineMeta = syncAuthoritativeFactFromEvent(envelope, session)

        if (event is RunnerEvent.ExecutionFinished) {
            session?.drained?.complete(Unit)
            return
        }
        val current = isCurrent(envelope.executionId)
        if (!current && session == null) return
        if (current) when (event) {
            is RunnerEvent.Progress -> {
                // Progress 行就是 contentText 的 done/total · label，再当 status 会叠一遍
                _lastPipelineNode.value = null
                _lastFocus.value = null
                recentAgentFocus.clear()
                _liveUpdateStatus.value = null
            }
            is RunnerEvent.Callback -> {
                PipelineNodeStatus.nameOf(event.message, event.details)?.let {
                    _lastPipelineNode.value = it
                    refreshLiveStatus()
                }
            }
            is RunnerEvent.Focus -> {
                focusPlainText(event.focus.content).lineSequence()
                    .firstOrNull { it.isNotBlank() }
                    ?.trim()
                    ?.let {
                        _lastFocus.value = it
                        refreshLiveStatus()
                    }
            }
            is RunnerEvent.AgentOutput -> {
                if (!event.fromStderr) {
                    parseStructuredAgentLine(event.line)?.let {
                        recentAgentFocus.record(it.kind, it.text)
                        if (logVisibility.value.allows(it.kind.toSeverityFilter())) _lastFocus.value = null
                        refreshLiveStatus()
                    }
                }
            }
            else -> Unit
        }
        val entry = synchronized(composerLock) {
            composer.compose(
                event = event,
                id = nextId.incrementAndGet(),
                atMillis = clock(),
                context = RunLogContext(
                    currentTaskName = envelope.taskLabel,
                    resourceLabel = session?.resourceLabel,
                    resourceBundleCount = session?.resourceBundleCount,
                    executionId = envelope.executionId,
                ),
            )
        } ?: return
        // AgentExited 的 detail 是退出前攒下的 stderr 尾巴，非调试模式也落盘，避免导出缺死因
        publish(
            entry = entry,
            session = session,
            current = current,
            updateLiveStatus = event !is RunnerEvent.Progress,
            writeDetail = includeDetails() || event is RunnerEvent.AgentExited,
            metadata = lineMeta,
        )
    }

    /** 仅从控制端产出的结构化事实更新权威快照（Progress/TaskFinished/ExecutionFinished），绝不解析外层 Callback 文本。 */
    private fun syncAuthoritativeFactFromEvent(envelope: RunnerEventEnvelope, session: Session?): LineMetadata {
        val nowMs = clock()
        return when (val event = envelope.event) {
            is RunnerEvent.Progress -> {
                val instanceId = event.taskInstanceId.trim().ifEmpty {
                    session?.taskInstanceIds?.getOrNull(event.completed)
                        ?: "${event.taskName}#${event.completed + 1}"
                }
                if (session != null) {
                    val prev = session.activeTraceContext
                    val switched = prev.taskInstanceId != instanceId || prev.taskAttempt != event.taskAttempt
                    val updated = prev.withTask(
                        taskName = event.taskName,
                        taskInstanceId = instanceId,
                        taskAttempt = event.taskAttempt,
                    )
                    session.activeTraceContext = if (switched) {
                        updated.withStage(opStage = null, roundIndex = TraceContext.UNSET_ROUND_INDEX).withError(null)
                    } else {
                        updated
                    }
                }
                val snap = progressAggregator.onTaskStarted(
                    executionId = envelope.executionId,
                    taskInstanceId = instanceId,
                    taskAttempt = event.taskAttempt,
                    receivedAtEpochMs = nowMs,
                )
                persistSnapshotAsync(snap)
                LineMetadata(
                    taskInstanceId = instanceId,
                    taskAttempt = event.taskAttempt,
                    outcome = EventOutcome.STARTED.name,
                )
            }

            is RunnerEvent.TaskFinished -> {
                val instanceId = event.taskInstanceId.trim().ifEmpty {
                    session?.taskInstanceIds?.getOrNull(event.index)
                        ?: "task#${event.index + 1}"
                }
                val status = when {
                    event.outcome != null -> event.outcome.toTaskLifecycleStatus()
                    event.cancelled -> TaskLifecycleStatus.CANCELLED
                    event.success -> TaskLifecycleStatus.SUCCEEDED
                    else -> TaskLifecycleStatus.FAILED
                }
                val effectiveErrorCode = when {
                    !event.errorCode.isNullOrBlank() -> event.errorCode
                    event.outcome == TaskOutcome.RESULT_MISSING -> ObservabilityErrorCode.RESULT_MISSING
                    event.outcome == TaskOutcome.BLOCKED -> ObservabilityErrorCode.DEPENDENCY_NOT_READY
                    else -> null
                }
                val eventId = event.eventId?.takeIf(String::isNotBlank)
                    ?: "tf-${envelope.executionId}-$instanceId-${event.taskAttempt}-$nowMs"
                val stage = event.lastStage?.takeIf(String::isNotBlank)
                    ?: if (status == TaskLifecycleStatus.BLOCKED) "dispatch" else "task"
                val repeatCount = event.evidence["repeat_count"]?.toIntOrNull()?.takeIf { it > 1 }
                val effectiveOutcome = status.toEventOutcome()
                // 迟到的旧任务/旧 attempt 回调绝不覆写当前活跃任务的上下文
                if (session != null && !event.late) {
                    session.activeTraceContext = session.activeTraceContext
                        .withTask(
                            taskName = session.activeTraceContext.taskName,
                            taskInstanceId = instanceId,
                            taskAttempt = event.taskAttempt,
                        )
                        .withStage(opStage = stage)
                        .withError(effectiveErrorCode)
                }
                val snap = progressAggregator.onTaskSettled(
                    executionId = envelope.executionId,
                    taskInstanceId = instanceId,
                    taskAttempt = event.taskAttempt,
                    status = status,
                    eventId = eventId,
                    stage = stage,
                    errorCode = effectiveErrorCode,
                    causeEventId = event.causeEventId,
                    evidence = event.evidence,
                    wallTime = formatWallTime(nowMs),
                    receivedAtEpochMs = nowMs,
                    isLate = event.late,
                )
                persistSnapshotAsync(snap)
                recordStructuredFact(
                    StructuredLogEvent(
                        appSessionId = progressAggregator.appSessionId,
                        executionId = envelope.executionId,
                        taskInstanceId = instanceId,
                        taskAttempt = event.taskAttempt,
                        eventId = eventId,
                        source = "runner",
                        sourceSeq = StructuredLogEvent.positiveOrNull(event.sourceSeq),
                        wallTime = formatWallTime(nowMs),
                        wallTimeEpochMs = nowMs,
                        stage = stage,
                        event = when {
                            event.late -> "late_callback"
                            status == TaskLifecycleStatus.BLOCKED -> "task_blocked"
                            else -> "task_ended"
                        },
                        outcome = effectiveOutcome,
                        errorCode = effectiveErrorCode,
                        causeEventId = event.causeEventId,
                        evidence = event.evidence,
                        repeatCount = repeatCount,
                        critical = status != TaskLifecycleStatus.SUCCEEDED,
                        late = event.late,
                    ),
                )
                LineMetadata(
                    taskInstanceId = instanceId,
                    taskAttempt = event.taskAttempt,
                    errorCode = effectiveErrorCode,
                    causeEventId = event.causeEventId,
                    outcome = effectiveOutcome.name,
                )
            }

            is RunnerEvent.ExecutionFinished -> {
                reconcileExecutionResult(envelope.executionId, event.result, session, nowMs)
                LineMetadata()
            }

            is RunnerEvent.AgentOutput -> {
                if (!event.fromStderr && session != null) {
                    if (isPetitMetricLine(event.line)) {
                        parsePetitMetricLine(event.line)?.let { payload ->
                            if (payload.extras["event"] == OP_TIMING_EVENT_ROUND_METRICS) {
                                val roundIdx = payload.roundIndexOrNull()
                                val mTrace = TraceContext.sanitizeTraceId(payload.extras["trace_id"])
                                val mSpan = TraceContext.sanitizeSpanId(payload.extras["span_id"])
                                val prev = session.activeTraceContext
                                session.activeTraceContext = prev.copy(
                                    roundIndex = roundIdx ?: prev.roundIndex,
                                    traceId = prev.traceId ?: mTrace,
                                    spanId = prev.spanId ?: mSpan,
                                )
                            }
                        }
                    } else {
                        parseStructuredAgentLine(event.line)?.let { parsed ->
                            val prev = session.activeTraceContext
                            if (parsed.roundIndex != null || parsed.opStage != null) {
                                session.activeTraceContext = prev.copy(
                                    roundIndex = parsed.roundIndex ?: prev.roundIndex,
                                    opStage = parsed.opStage ?: prev.opStage,
                                )
                            }
                            val updatedCtx = session.activeTraceContext
                            return LineMetadata(
                                taskInstanceId = updatedCtx.taskInstanceId,
                                taskAttempt = updatedCtx.taskAttempt,
                                roundIndex = parsed.roundIndex ?: updatedCtx.roundIndex.takeIf { it >= 0 },
                                opStage = parsed.opStage ?: updatedCtx.opStage,
                            )
                        }
                    }
                }
                val ctx = session?.activeTraceContext
                LineMetadata(
                    taskInstanceId = ctx?.taskInstanceId,
                    taskAttempt = ctx?.taskAttempt,
                    roundIndex = ctx?.roundIndex?.takeIf { it >= 0 },
                    opStage = ctx?.opStage,
                )
            }

            is RunnerEvent.AgentExited -> {
                val ctx = session?.activeTraceContext
                LineMetadata(
                    taskInstanceId = ctx?.taskInstanceId,
                    taskAttempt = ctx?.taskAttempt,
                    outcome = EventOutcome.FAILED.name,
                )
            }

            else -> {
                val ctx = session?.activeTraceContext
                LineMetadata(
                    taskInstanceId = ctx?.taskInstanceId,
                    taskAttempt = ctx?.taskAttempt,
                )
            }
        }
    }

    private fun reconcileExecutionResult(
        executionId: String,
        result: ExecutionResult,
        session: Session?,
        nowMs: Long,
    ) {
        if (result.stopOrigin != StopOrigin.NONE) {
            progressAggregator.onStopRequested(executionId, result.stopOrigin.toStopSource())
        }
        result.taskResults.forEachIndexed { idx, taskResult ->
            val instanceId = taskResult.taskInstanceId.trim().ifEmpty {
                session?.taskInstanceIds?.getOrNull(idx) ?: "${taskResult.taskName}#${idx + 1}"
            }
            val currentTask = progressAggregator.currentSnapshot().tasks.firstOrNull { it.taskInstanceId == instanceId }
            if (currentTask == null || currentTask.status == TaskLifecycleStatus.PLANNED ||
                currentTask.status == TaskLifecycleStatus.RUNNING
            ) {
                val status = taskResult.outcome.toTaskLifecycleStatus()
                val effectiveErrorCode = when {
                    !taskResult.errorCode.isNullOrBlank() -> taskResult.errorCode
                    taskResult.outcome == TaskOutcome.RESULT_MISSING -> ObservabilityErrorCode.RESULT_MISSING
                    taskResult.outcome == TaskOutcome.BLOCKED -> ObservabilityErrorCode.DEPENDENCY_NOT_READY
                    else -> null
                }
                val fallbackStage = if (status == TaskLifecycleStatus.BLOCKED) "dispatch" else "task"
                progressAggregator.onTaskSettled(
                    executionId = executionId,
                    taskInstanceId = instanceId,
                    taskAttempt = taskResult.taskAttempt,
                    status = status,
                    eventId = taskResult.eventId ?: "res-$executionId-$instanceId-${taskResult.taskAttempt}",
                    stage = taskResult.lastStage?.takeIf(String::isNotBlank) ?: fallbackStage,
                    errorCode = effectiveErrorCode,
                    causeEventId = taskResult.causeEventId,
                    evidence = taskResult.evidence,
                    wallTime = formatWallTime(nowMs),
                    receivedAtEpochMs = nowMs,
                )
            }
        }
    }

    private fun settleSessionEndInAggregator(
        executionId: String,
        reason: RunEndReason,
        endedMs: Long,
    ): AuthoritativeRunSnapshot {
        val wall = formatWallTime(endedMs)
        return when (reason) {
            is RunEndReason.NotRun -> {
                val stop = if (reason.cause == NotRunCause.Cancelled) {
                    StopSource.USER_CANCEL
                } else {
                    StopSource.BUSINESS_FAILURE
                }
                progressAggregator.onStopRequested(executionId, stop)
                progressAggregator.endRun(
                    executionId = executionId,
                    requestedOutcome = SessionOutcome.NOT_RUN,
                    stage = "setup",
                    errorCode = if (reason.cause == NotRunCause.Cancelled) {
                        ObservabilityErrorCode.USER_CANCELLED
                    } else {
                        null
                    },
                    wallTime = wall,
                    endedAtEpochMs = endedMs,
                )
            }

            is RunEndReason.Ran -> {
                val result = reason.result
                reconcileExecutionResult(executionId, result, sessions[executionId], endedMs)
                val requested = when (result) {
                    is ExecutionResult.Completed -> SessionOutcome.COMPLETED
                    is ExecutionResult.CompletedWithFailures -> SessionOutcome.COMPLETED_WITH_FAILURES
                    is ExecutionResult.Cancelled -> SessionOutcome.CANCELLED
                    is ExecutionResult.Failed -> SessionOutcome.FAILED
                }
                progressAggregator.endRun(
                    executionId = executionId,
                    requestedOutcome = requested,
                    eventId = result.causeEventId,
                    stage = "session",
                    errorCode = result.errorCode,
                    wallTime = wall,
                    endedAtEpochMs = endedMs,
                )
            }
        }
    }

    private fun publish(
        entry: RunLogEntry,
        session: Session?,
        current: Boolean,
        updateLiveStatus: Boolean = true,
        /** 默认只有调试模式才落 detail（details_json 太占地方）；自带堆栈的行另说 */
        writeDetail: Boolean = includeDetails(),
        metadata: LineMetadata = LineMetadata(),
    ) {
        val needsUiRender = current && (entry.isEssential || entry.kind == RunLogKind.Debug)
        val needsFileRender = session?.writer != null
        // 同一条 entry.text 最多渲染一次，UI 状态栏与 JSONL 落盘复用同一成品字符串
        val renderedText = if (needsUiRender || needsFileRender) renderText(entry.text) else null

        if (current) {
            if (needsUiRender && renderedText != null) {
                // 这一句进通知栏，只有 focus 的正文带记号；落盘那份留原文，历史页照样渲染
                (if (entry.kind == RunLogKind.Focus) focusPlainText(renderedText) else renderedText).lineSequence()
                    .firstOrNull { it.isNotBlank() }
                    ?.trim()
                    ?.let {
                        recentDisplay.record(entry.kind, it)
                        _lastUserFacing.value = recentDisplay.latest(logVisibility.value)
                        if (updateLiveStatus) refreshLiveStatus()
                    }
            }
            val capacity = activeCapacity()
            synchronized(uiLock) {
                if (entry.isEssential) {
                    while (progressBuffer.size >= capacity) progressBuffer.removeFirst()
                    progressBuffer.addLast(entry)
                } else {
                    while (rawBuffer.size >= capacity) {
                        rawBuffer.removeFirst()
                        omittedRaw++
                    }
                    rawBuffer.addLast(entry)
                }
            }
            uiDirty.trySend(Unit)
        }

        // 没开会话就只留内存：会话之外的事件（比如空闲期的服务日志）不该凭空造出一个文件
        if (session?.writer == null || renderedText == null) return
        val ctx = session.activeTraceContext
        session.pending.add(
            RunSessionRecord.Line(
                atMillis = entry.atMillis,
                kind = entry.kind,
                text = renderedText,
                detail = entry.detail?.takeIf { writeDetail },
                task = entry.task,
                taskInstanceId = metadata.taskInstanceId ?: ctx.taskInstanceId,
                taskAttempt = metadata.taskAttempt ?: ctx.taskAttempt,
                errorCode = metadata.errorCode,
                causeEventId = metadata.causeEventId,
                outcome = metadata.outcome,
                traceId = ctx.traceId,
                spanId = ctx.spanId,
                roundIndex = metadata.roundIndex ?: ctx.roundIndex.takeIf { it >= 0 },
                opStage = metadata.opStage ?: ctx.opStage,
            ),
        )
        if (entry.kind == RunLogKind.Error) {
            session.urgentFlush.trySend(Unit)
        }
        session.diskDirty.trySend(Unit)
    }

    private fun markLocalStorageDegraded(reason: String) {
        val current = progressAggregator.currentSnapshot().diagnosticsHealth
        progressAggregator.updateDiagnosticsHealth(
            DiagnosticsHealth(
                degraded = true,
                incompleteNoticeKey = "obs_warn_diagnostics_incomplete",
                droppedMetricsCount = current.droppedMetricsCount,
                droppedNonCriticalCount = current.droppedNonCriticalCount,
                degradeReason = current.degradeReason ?: reason,
            ),
        )
    }

    private fun persistSnapshotAsync(snapshot: AuthoritativeRunSnapshot) {
        val targetStore = structuredStore ?: return
        scope.launch {
            runCatching { targetStore.saveSnapshot(snapshot) }
                .onFailure { Timber.w(it, "persist authoritative snapshot failed") }
        }
    }

    private fun isCurrent(executionId: String): Boolean =
        latestExecutionId.let { it == null || it == executionId }

    private fun resetLiveStatus() {
        recentDisplay.clear()
        recentAgentFocus.clear()
        _lastUserFacing.value = null
        _lastFocus.value = null
        _lastPipelineNode.value = null
        _liveUpdateStatus.value = null
    }

    private fun refreshLiveStatus() {
        val policy = logVisibility.value
        _lastUserFacing.value = recentDisplay.latest(policy)
        _liveUpdateStatus.value = resolveLiveUpdateStatus(
            focus = _lastFocus.value.takeIf { policy.info } ?: recentAgentFocus.latest(policy),
            pipelineNode = _lastPipelineNode.value.takeIf { policy.info },
            fallback = _lastUserFacing.value,
        )
    }

    private fun publishBuffered() {
        val capacity = activeCapacity()
        _runLog.value = synchronized(uiLock) {
            RunLogSnapshot(
                progress = progressBuffer.toList(),
                all = mergeById(progressBuffer, rawBuffer),
                omittedRaw = omittedRaw,
                firstRawId = rawBuffer.firstOrNull()?.id,
                capacity = capacity,
            )
        }
    }

    /** 攒批落盘；整批只 flush 一次，写盘失败降级不抛异常 */
    private suspend fun flushPending(session: Session) {
        if (session.pending.isEmpty()) return
        withContext(MaaDispatchers.IO) {
            fileLock.withLock {
                // end 已经把它摘掉并关了文件
                if (!sessions.containsValue(session)) return@withLock
                val writer = session.writer ?: return@withLock
                // poll 到空而不是 toList()+clear()：后者会和并发入队抢，中间那几条直接丢
                val batch = buildList {
                    while (true) add(session.pending.poll() ?: break)
                }
                if (!writer.writeChecked(batch)) {
                    markLocalStorageDegraded("session_log_flush_failed")
                }
            }
        }
    }

    private fun formatWallTime(epochMs: Long): String =
        OffsetDateTime.ofInstant(Instant.ofEpochMilli(epochMs), ZoneId.systemDefault()).toString()

    internal companion object {
        /** UI 列表合并发布节拍（仍由 uiDirty 信号驱动，保持界面流畅） */
        const val FLUSH_INTERVAL_MS = 75L

        /** 磁盘落盘事件合并窗口（250-500ms 区间取 350ms，减少刷盘唤醒；错误与停机立即刷盘） */
        const val DISK_FLUSH_INTERVAL_MS = 350L

        /** 要盖过 focus `{image}` 取帧的 3s 超时：marker 排在那条 focus 后面 */
        const val DRAIN_TIMEOUT_MS = 5_000L
    }
}

/**
 * 两档各自保持入缓冲顺序，按 id 线性归并出「全部」档
 *
 * id 在入缓冲前分配，[RunLogRecorder.note] 与合成协程并发时两档之间可能差一位；
 * 归并只决定交错位置，不丢不重
 */
private fun mergeById(a: List<RunLogEntry>, b: List<RunLogEntry>): List<RunLogEntry> {
    val merged = ArrayList<RunLogEntry>(a.size + b.size)
    var i = 0
    var j = 0
    while (i < a.size && j < b.size) {
        merged.add(if (a[i].id <= b[j].id) a[i++] else b[j++])
    }
    while (i < a.size) merged.add(a[i++])
    while (j < b.size) merged.add(b[j++])
    return merged
}

private fun RunNote.asRunLogKind(): RunLogKind = when (this) {
    RunNote.Debug -> RunLogKind.Debug
    RunNote.Info -> RunLogKind.Info
    RunNote.Warning -> RunLogKind.Warning
    RunNote.Error -> RunLogKind.Error
}

private fun TaskOutcome.toTaskLifecycleStatus(): TaskLifecycleStatus = when (this) {
    TaskOutcome.SUCCEEDED -> TaskLifecycleStatus.SUCCEEDED
    TaskOutcome.FAILED, TaskOutcome.RESULT_MISSING -> TaskLifecycleStatus.FAILED
    TaskOutcome.CANCELLED -> TaskLifecycleStatus.CANCELLED
    TaskOutcome.BLOCKED -> TaskLifecycleStatus.BLOCKED
    TaskOutcome.SKIPPED -> TaskLifecycleStatus.SKIPPED
}

private fun TaskLifecycleStatus.toEventOutcome(): EventOutcome = when (this) {
    TaskLifecycleStatus.PLANNED -> EventOutcome.PLANNED
    TaskLifecycleStatus.RUNNING -> EventOutcome.RUNNING
    TaskLifecycleStatus.SUCCEEDED -> EventOutcome.SUCCEEDED
    TaskLifecycleStatus.FAILED -> EventOutcome.FAILED
    TaskLifecycleStatus.CANCELLED -> EventOutcome.CANCELLED
    TaskLifecycleStatus.BLOCKED -> EventOutcome.BLOCKED
    TaskLifecycleStatus.SKIPPED -> EventOutcome.SKIPPED
}

private fun StopOrigin.toStopSource(): StopSource = when (this) {
    StopOrigin.NONE -> StopSource.NONE
    StopOrigin.USER_CANCEL -> StopSource.USER_CANCEL
    StopOrigin.BUSINESS_FAILURE -> StopSource.BUSINESS_FAILURE
    StopOrigin.DISPLAY_INVALID -> StopSource.DISPLAY_INVALID
    StopOrigin.TIMEOUT -> StopSource.TIMEOUT
    StopOrigin.WATCHDOG -> StopSource.WATCHDOG
    StopOrigin.REMOTE_GONE -> StopSource.REMOTE_GONE
}

private fun SessionOutcome.toEventOutcome(): EventOutcome = when (this) {
    SessionOutcome.PENDING -> EventOutcome.UNKNOWN
    SessionOutcome.NOT_RUN -> EventOutcome.NOT_RUN
    SessionOutcome.COMPLETED -> EventOutcome.SUCCEEDED
    SessionOutcome.COMPLETED_WITH_FAILURES -> EventOutcome.FAILED
    SessionOutcome.FAILED -> EventOutcome.FAILED
    SessionOutcome.CANCELLED -> EventOutcome.CANCELLED
    SessionOutcome.INTERRUPTED -> EventOutcome.INTERRUPTED
}

private fun SessionOutcome.toSessionOutcome(fallback: RunEndReason): RunSessionOutcome = when (this) {
    SessionOutcome.COMPLETED -> RunSessionOutcome.COMPLETED
    SessionOutcome.COMPLETED_WITH_FAILURES -> RunSessionOutcome.COMPLETED_WITH_FAILURES
    SessionOutcome.CANCELLED -> RunSessionOutcome.CANCELLED
    SessionOutcome.FAILED -> RunSessionOutcome.FAILED
    SessionOutcome.NOT_RUN -> RunSessionOutcome.NOT_RUN
    SessionOutcome.INTERRUPTED -> RunSessionOutcome.INTERRUPTED
    SessionOutcome.PENDING -> fallback.toSessionOutcome()
}
