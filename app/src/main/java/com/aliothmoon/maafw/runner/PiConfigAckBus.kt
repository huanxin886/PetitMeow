package com.aliothmoon.maafw.runner

import io.github.huanxin886.petitmeow.core.pi.PiConfigAck
import io.github.huanxin886.petitmeow.core.pi.PiConfigAckMismatchException
import io.github.huanxin886.petitmeow.core.pi.PiConfigErrorCode
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import io.github.huanxin886.petitmeow.core.pi.PiRunConfigStamp
import java.util.concurrent.ConcurrentHashMap

/** 精确关联键：避免同名多实例按 taskName 互相覆盖或串用回执。 */
data class AckCorrelationKey(
    val sessionId: String,
    val taskInstanceId: String,
    val action: String,
    val sequence: Int,
)

/** 配置回执异步核验事件：完整区分三态（请求值 / 归一化期望值 / C++ 实际解析值）及各类异常。 */
sealed interface PiConfigAckEvent {
    val sessionId: String
    val errorCode: String?
    val reason: String
    val hardReject: Boolean

    data class Verified(
        val stamp: PiRunConfigStamp,
        val ack: PiConfigAck,
        val requestedJson: String,
        val expectedSemanticJson: String,
        val actualSemanticJson: String,
    ) : PiConfigAckEvent {
        override val sessionId: String = stamp.sessionId
        override val errorCode: String? = null
        override val reason: String = "verified"
        override val hardReject: Boolean = false
    }

    data class Duplicate(
        val stamp: PiRunConfigStamp,
        val ack: PiConfigAck,
        val conflicting: Boolean,
        override val errorCode: String = PiConfigErrorCode.CONFIG_ACK_DUPLICATE,
        override val reason: String,
    ) : PiConfigAckEvent {
        override val sessionId: String = stamp.sessionId
        override val hardReject: Boolean = conflicting
    }

    data class WrongInstance(
        override val sessionId: String,
        val ack: PiConfigAck,
        override val errorCode: String = PiConfigErrorCode.CONFIG_ACK_WRONG_INSTANCE,
        override val reason: String,
    ) : PiConfigAckEvent {
        override val hardReject: Boolean = true
    }

    data class OutOfOrder(
        override val sessionId: String,
        val expectedSequence: Int,
        val ack: PiConfigAck,
        val stale: Boolean,
        override val errorCode: String = PiConfigErrorCode.CONFIG_ACK_OUT_OF_ORDER,
        override val reason: String,
    ) : PiConfigAckEvent {
        override val hardReject: Boolean = !stale
    }

    data class Rejected(
        val stamp: PiRunConfigStamp,
        val ack: PiConfigAck,
        override val errorCode: String,
        override val reason: String,
        val requestedJson: String,
        val expectedSemanticJson: String,
        val actualSemanticJson: String,
    ) : PiConfigAckEvent {
        override val sessionId: String = stamp.sessionId
        override val hardReject: Boolean = true
    }

    data class Malformed(
        override val sessionId: String,
        val rawLine: String,
        override val errorCode: String = PiConfigErrorCode.CONFIG_ACK_MALFORMED,
        override val reason: String,
    ) : PiConfigAckEvent {
        override val hardReject: Boolean = true
    }

    data class Timeout(
        val stamp: PiRunConfigStamp,
        val timeoutMs: Long,
        override val errorCode: String = PiConfigErrorCode.CONFIG_ACK_TIMEOUT,
        override val reason: String,
    ) : PiConfigAckEvent {
        override val sessionId: String = stamp.sessionId
        override val hardReject: Boolean = true
    }
}

/**
 * 进程内配置回执总线：承接 [RunLogComposer] 截获的 `@@PETIT:CONFIG_ACK@@` 协议行并路由到活跃会话。
 *
 * 关键不变量：
 * 1. 严禁阻塞 stdout 泵线程或让同步 Action 等待回执回信（完全异步、非阻塞）；
 * 2. 以 `sessionId + taskInstanceId + action + sequence` 精确关联，彻底隔离同名多实例；
 * 3. 显式处理重复、错实例、乱序、超时、语义漂移与 C++ 拒收，违约时通过硬拒绝回调立即停机。
 */
object PiConfigAckBus {

    private class SessionState(
        val sessionId: String,
        initialStamps: List<PiRunConfigStamp>,
        val onEvent: (PiConfigAckEvent) -> Unit,
        val onStampsSynced: ((List<PiRunConfigStamp>) -> Unit)? = null,
        val legacyOnAck: ((PiRunConfigStamp, PiConfigAck) -> Unit)? = null,
    ) {
        val lock = Any()
        var stamps: List<PiRunConfigStamp> = initialStamps
            private set
        var stampsByKey: Map<AckCorrelationKey, PiRunConfigStamp> = emptyMap()
            private set
        var stampsByInstanceAndAction: Map<Pair<String, String>, List<PiRunConfigStamp>> = emptyMap()
            private set
        var legacyStampsByTask: Map<String, PiRunConfigStamp> = emptyMap()
            private set
        val settledAcks = LinkedHashMap<AckCorrelationKey, PiConfigAck>()
        val settledLegacyTasks = LinkedHashMap<String, PiConfigAck>()
        /** 声明式前置节点已失败/中止且从未进入 C++ 自定义动作的戳记：免除回执超时并推进期望序号，防连带误杀后续任务。 */
        val preActionTerminatedKeys = LinkedHashSet<AckCorrelationKey>()
        val preActionTerminatedLegacyTasks = LinkedHashSet<String>()
        val hardRejectHandlers = mutableListOf<(PiConfigAckEvent) -> Unit>()
        var nextExpectedSequence: Int = 1

        init {
            rebuildIndexesLocked(initialStamps)
        }

        fun rebuildIndexesLocked(updated: List<PiRunConfigStamp>) {
            stamps = updated
            stampsByKey = updated
                .filter { it.taskInstanceId.isNotBlank() }
                .associateBy {
                    AckCorrelationKey(
                        sessionId = it.sessionId,
                        taskInstanceId = it.taskInstanceId,
                        action = it.action.ifBlank { it.entryNode },
                        sequence = it.sequence,
                    )
                }
            stampsByInstanceAndAction = updated
                .filter { it.taskInstanceId.isNotBlank() }
                .groupBy { it.taskInstanceId to it.action.ifBlank { it.entryNode } }
            legacyStampsByTask = updated
                .filter { it.taskInstanceId.isBlank() }
                .associateBy { it.taskName }
            // 仅追踪 expectsAck==true（真正注戳的自定义动作）的顺序，避免前置非自定义任务永不发 ACK 导致后续合法任务误判乱序
            nextExpectedSequence = stampsByKey.entries
                .asSequence()
                .filter { (key, stamp) ->
                    stamp.expectsAck &&
                        key.sequence > 0 &&
                        key !in settledAcks &&
                        key !in preActionTerminatedKeys
                }
                .map { it.key.sequence }
                .minOrNull()
                ?: ((stampsByKey.keys.maxOfOrNull { it.sequence } ?: 0) + 1)
        }
    }

    private val sessions = ConcurrentHashMap<String, SessionState>()
    /** 允许 RunLauncher 在 Hook 注册之前预挂硬拒绝回调，Hook 注册时自动合并。 */
    private val pendingHardRejectHandlers = ConcurrentHashMap<String, MutableList<(PiConfigAckEvent) -> Unit>>()

    /** 兼容旧调用方（保留给既有测试与 v1 场景）。 */
    fun registerSession(
        sessionId: String,
        stamps: List<PiRunConfigStamp>,
        onAck: (PiRunConfigStamp, PiConfigAck) -> Unit,
    ) {
        registerSessionV2(
            sessionId = sessionId,
            stamps = stamps,
            onEvent = { event ->
                when (event) {
                    is PiConfigAckEvent.Verified -> onAck(event.stamp, event.ack)
                    is PiConfigAckEvent.Rejected -> onAck(event.stamp, event.ack)
                    else -> Unit
                }
            },
            legacyOnAck = onAck,
        )
    }

    fun registerSessionV2(
        sessionId: String,
        stamps: List<PiRunConfigStamp>,
        onEvent: (PiConfigAckEvent) -> Unit,
        onHardReject: ((PiConfigAckEvent) -> Unit)? = null,
        onStampsSynced: ((List<PiRunConfigStamp>) -> Unit)? = null,
        legacyOnAck: ((PiRunConfigStamp, PiConfigAck) -> Unit)? = null,
    ) {
        if (stamps.isEmpty()) return
        val state = SessionState(
            sessionId = sessionId,
            initialStamps = stamps,
            onEvent = onEvent,
            onStampsSynced = onStampsSynced,
            legacyOnAck = legacyOnAck,
        )
        if (onHardReject != null) {
            state.hardRejectHandlers += onHardReject
        }
        pendingHardRejectHandlers.remove(sessionId)?.let { preAttached ->
            synchronized(preAttached) { state.hardRejectHandlers += preAttached }
        }
        sessions[sessionId] = state
    }

    /** 允许编排层（[RunLauncher]）为某会话挂接硬拒绝停机回调，无需改动 Hook 构造签名。 */
    fun attachHardRejectHandler(sessionId: String, handler: (PiConfigAckEvent) -> Unit) {
        val existing = sessions[sessionId]
        if (existing != null) {
            synchronized(existing.lock) {
                existing.hardRejectHandlers += handler
            }
            return
        }
        val list = pendingHardRejectHandlers.computeIfAbsent(sessionId) { mutableListOf() }
        synchronized(list) {
            list += handler
        }
        // 避免并发注册竞态：若此时 sessions 刚出现则顺手合并
        sessions[sessionId]?.let { late ->
            val drained = pendingHardRejectHandlers.remove(sessionId) ?: return
            synchronized(drained) {
                synchronized(late.lock) {
                    late.hardRejectHandlers += drained
                }
            }
        }
    }

    fun hasSession(sessionId: String): Boolean = sessions.containsKey(sessionId)

    /** 读取会话当前权威戳记列表，供 Hook 动态查询最新 `expectsAck` 集合，避免被旧闭包锁住。 */
    fun currentStamps(sessionId: String): List<PiRunConfigStamp> {
        val existing = sessions[sessionId] ?: return emptyList()
        return synchronized(existing.lock) { existing.stamps }
    }

    /** 派发层结合 `basePipelineNodes` 算完最终注戳清单后同步 `expectsAck` 与语义戳记，保持与实际注戳逐项同源。 */
    fun syncSessionStamps(sessionId: String, stamps: List<PiRunConfigStamp>) {
        if (stamps.isEmpty()) return
        val existing = sessions[sessionId] ?: return
        synchronized(existing.lock) {
            existing.rebuildIndexesLocked(stamps)
        }
        existing.onStampsSynced?.invoke(stamps)
    }

    fun unregisterSession(sessionId: String) {
        sessions.remove(sessionId)
        pendingHardRejectHandlers.remove(sessionId)
    }

    fun isAckSettled(sessionId: String, stamp: PiRunConfigStamp): Boolean {
        val state = sessions[sessionId] ?: return true
        synchronized(state.lock) {
            if (stamp.taskInstanceId.isNotBlank()) {
                val key = AckCorrelationKey(
                    sessionId = stamp.sessionId,
                    taskInstanceId = stamp.taskInstanceId,
                    action = stamp.action.ifBlank { stamp.entryNode },
                    sequence = stamp.sequence,
                )
                return key in state.settledAcks || key in state.preActionTerminatedKeys
            }
            return stamp.taskName in state.settledLegacyTasks || stamp.taskName in state.preActionTerminatedLegacyTasks
        }
    }

    /**
     * 标记任务在进入 C++ 自定义动作前就已在声明式前置节点失败/中止结束（如手机菜单未打开），
     * 避免异步超时守护干等 30s 误报 `CONFIG_ACK_TIMEOUT`，同时推进期望序号防止后续任务误判 `CONFIG_ACK_OUT_OF_ORDER`。
     */
    fun markTaskEndedBeforeAction(
        sessionId: String,
        stamp: PiRunConfigStamp,
    ): Boolean {
        val state = sessions[sessionId] ?: return false
        synchronized(state.lock) {
            if (stamp.taskInstanceId.isNotBlank()) {
                val key = AckCorrelationKey(
                    sessionId = stamp.sessionId,
                    taskInstanceId = stamp.taskInstanceId,
                    action = stamp.action.ifBlank { stamp.entryNode },
                    sequence = stamp.sequence,
                )
                if (key in state.settledAcks || key in state.preActionTerminatedKeys) return false
                state.preActionTerminatedKeys += key
                advanceExpectedSequenceLocked(state)
                return true
            }
            if (stamp.taskName in state.settledLegacyTasks || stamp.taskName in state.preActionTerminatedLegacyTasks) {
                return false
            }
            state.preActionTerminatedLegacyTasks += stamp.taskName
            return true
        }
    }

    /** 由异步超时守护在超限时调用（绝不阻塞同步 Action）：若该戳记仍未收到回执则发出超时硬拒绝。 */
    fun reportTimeoutIfUnsettled(
        sessionId: String,
        stamp: PiRunConfigStamp,
        timeoutMs: Long,
    ): Boolean {
        val state = sessions[sessionId] ?: return false
        val event: PiConfigAckEvent.Timeout
        val rejectHandlers: List<(PiConfigAckEvent) -> Unit>
        synchronized(state.lock) {
            val settled = if (stamp.taskInstanceId.isNotBlank()) {
                val key = AckCorrelationKey(
                    sessionId = stamp.sessionId,
                    taskInstanceId = stamp.taskInstanceId,
                    action = stamp.action.ifBlank { stamp.entryNode },
                    sequence = stamp.sequence,
                )
                key in state.settledAcks || key in state.preActionTerminatedKeys
            } else {
                stamp.taskName in state.settledLegacyTasks || stamp.taskName in state.preActionTerminatedLegacyTasks
            }
            if (settled) return false
            event = PiConfigAckEvent.Timeout(
                stamp = stamp,
                timeoutMs = timeoutMs,
                reason = "Config ACK timed out after ${timeoutMs}ms for session=$sessionId taskInstanceId=${stamp.taskInstanceId} action=${stamp.action} seq=${stamp.sequence}",
            )
            rejectHandlers = state.hardRejectHandlers.toList()
        }
        dispatchEvent(state, event, rejectHandlers)
        return true
    }

    /**
     * Intercept a single agent stdout line; returns true if it carries the `@@PETIT:CONFIG_ACK@@` protocol header.
     *
     * When [sourceExecutionId] (from trusted outer [RunnerEventEnvelope.executionId]) is provided:
     * - Output from an unregistered/old execution is ignored so late ACKs from run A never kill run B;
     * - Malformed payloads or inner sessionId mismatches are delivered strictly to [sourceExecutionId].
     */
    fun onAckLine(line: String, sourceExecutionId: String? = null): Boolean {
        if (!PiPipelineDeepMerger.isConfigAckLine(line)) return false
        val ack = PiPipelineDeepMerger.parseConfigAckLine(line)
        val trustedSourceId = sourceExecutionId?.takeIf(String::isNotBlank)

        if (trustedSourceId != null) {
            val sourceState = sessions[trustedSourceId] ?: return true
            if (ack == null) {
                val event = PiConfigAckEvent.Malformed(
                    sessionId = trustedSourceId,
                    rawLine = line.take(512),
                    reason = "Malformed @@PETIT:CONFIG_ACK@@ JSON payload",
                )
                val handlers = synchronized(sourceState.lock) { sourceState.hardRejectHandlers.toList() }
                dispatchEvent(sourceState, event, handlers)
                return true
            }
            if (ack.sessionId != trustedSourceId) {
                val event = PiConfigAckEvent.WrongInstance(
                    sessionId = trustedSourceId,
                    ack = ack,
                    reason = "In-run session mismatch: envelope executionId=$trustedSourceId received ack for session=${ack.sessionId} taskInstanceId=${ack.taskInstanceId}",
                )
                val handlers = synchronized(sourceState.lock) { sourceState.hardRejectHandlers.toList() }
                dispatchEvent(sourceState, event, handlers)
                return true
            }
            val outcome: Pair<PiConfigAckEvent, List<(PiConfigAckEvent) -> Unit>> = synchronized(sourceState.lock) {
                val event = evaluateAckLocked(sourceState, ack)
                val handlers = if (event.hardReject) sourceState.hardRejectHandlers.toList() else emptyList()
                event to handlers
            }
            dispatchEvent(sourceState, outcome.first, outcome.second)
            return true
        }

        if (ack == null) {
            for ((sid, state) in sessions) {
                val event = PiConfigAckEvent.Malformed(
                    sessionId = sid,
                    rawLine = line.take(512),
                    reason = "Malformed @@PETIT:CONFIG_ACK@@ JSON payload",
                )
                val handlers = synchronized(state.lock) { state.hardRejectHandlers.toList() }
                dispatchEvent(state, event, handlers)
            }
            return true
        }

        // Without trusted outer executionId, never kill an unrelated active session just because
        // repeated runs of the same config share taskInstanceId/taskName.
        val state = sessions[ack.sessionId] ?: return true

        val outcome: Pair<PiConfigAckEvent, List<(PiConfigAckEvent) -> Unit>> = synchronized(state.lock) {
            val event = evaluateAckLocked(state, ack)
            val handlers = if (event.hardReject) state.hardRejectHandlers.toList() else emptyList()
            event to handlers
        }
        dispatchEvent(state, outcome.first, outcome.second)
        return true
    }

    private fun evaluateAckLocked(state: SessionState, ack: PiConfigAck): PiConfigAckEvent {
        val hasV2Stamps = state.stampsByKey.isNotEmpty()
        val isLegacyV1Ack = ack.schemaVersion < 2 && ack.taskInstanceId.isBlank() && ack.sequence == 0

        if (!hasV2Stamps && isLegacyV1Ack) {
            return evaluateLegacyV1AckLocked(state, ack)
        }

        // 会话存在带 taskInstanceId 的 v2 戳记时，禁止空 instanceId 或缺 action/sequence 的回执绕过关联校验
        val ackAction = ack.action.ifBlank { ack.taskName }
        if (ack.taskInstanceId.isBlank() || ackAction.isBlank() || ack.sequence <= 0) {
            return PiConfigAckEvent.WrongInstance(
                sessionId = state.sessionId,
                ack = ack,
                reason = "Missing correlation tuple in v2 ACK (taskInstanceId='${ack.taskInstanceId}', action='$ackAction', sequence=${ack.sequence})",
            )
        }

        val key = AckCorrelationKey(
            sessionId = ack.sessionId,
            taskInstanceId = ack.taskInstanceId,
            action = ackAction,
            sequence = ack.sequence,
        )

        // 1. 重复回执检测：完全一致做幂等告警，负载冲突则硬拒绝
        val previous = state.settledAcks[key]
        if (previous != null) {
            val conflicting = !acksEquivalent(previous, ack)
            val stamp = state.stampsByKey.getValue(key)
            return PiConfigAckEvent.Duplicate(
                stamp = stamp,
                ack = ack,
                conflicting = conflicting,
                reason = if (conflicting) {
                    "Conflicting duplicate ACK for $key (prevHash=${previous.semanticHash}, newHash=${ack.semanticHash})"
                } else {
                    "Idempotent duplicate ACK ignored for $key"
                },
            )
        }

        // 2. 精确查表：区分「同实例错序号（乱序）」与「未知实例/错动作（串用）」
        val stamp = state.stampsByKey[key]
        if (stamp == null) {
            val sameInstanceStamps = state.stampsByInstanceAndAction[ack.taskInstanceId to ackAction]
            if (!sameInstanceStamps.isNullOrEmpty()) {
                val expectedSeq = sameInstanceStamps.first().sequence
                val stale = ack.sequence < state.nextExpectedSequence
                return PiConfigAckEvent.OutOfOrder(
                    sessionId = state.sessionId,
                    expectedSequence = expectedSeq,
                    ack = ack,
                    stale = stale,
                    reason = "Out-of-order ACK sequence for ${ack.taskInstanceId}/$ackAction: expected=$expectedSeq, got=${ack.sequence}",
                )
            }
            return PiConfigAckEvent.WrongInstance(
                sessionId = state.sessionId,
                ack = ack,
                reason = "Unknown taskInstanceId/action in session=${state.sessionId}: taskInstanceId=${ack.taskInstanceId}, action=$ackAction, seq=${ack.sequence}",
            )
        }

        // 3. 顺序校验：仅检查前置 `expectsAck == true` 且尚未结算的任务，跳过永不发 ACK 的普通非自定义任务与声明式前置失败任务
        if (stamp.expectsAck && ack.sequence > state.nextExpectedSequence) {
            val hasUnsettledEarlier = state.stampsByKey.entries.any { (earlierKey, earlierStamp) ->
                earlierStamp.expectsAck &&
                    earlierKey.sequence < ack.sequence &&
                    earlierKey !in state.settledAcks &&
                    earlierKey !in state.preActionTerminatedKeys
            }
            if (hasUnsettledEarlier) {
                return PiConfigAckEvent.OutOfOrder(
                    sessionId = state.sessionId,
                    expectedSequence = state.nextExpectedSequence,
                    ack = ack,
                    stale = false,
                    reason = "Out-of-order ACK: expected sequence=${state.nextExpectedSequence}, got sequence=${ack.sequence} (${ack.taskInstanceId})",
                )
            }
        }

        val actualJson = ack.actualValues?.let(PiPipelineDeepMerger::encodeCanonicalObject).orEmpty()
        return try {
            PiPipelineDeepMerger.verifyAckOrThrow(stamp, ack)
            state.settledAcks[key] = ack
            advanceExpectedSequenceLocked(state)
            PiConfigAckEvent.Verified(
                stamp = stamp,
                ack = ack,
                requestedJson = stamp.requestedJson,
                expectedSemanticJson = stamp.expectedSemanticJson,
                actualSemanticJson = actualJson,
            )
        } catch (mismatch: PiConfigAckMismatchException) {
            state.settledAcks[key] = ack
            PiConfigAckEvent.Rejected(
                stamp = stamp,
                ack = ack,
                errorCode = mismatch.errorCode,
                reason = mismatch.message ?: "PI V2 ConfigAck verification failed",
                requestedJson = stamp.requestedJson,
                expectedSemanticJson = stamp.expectedSemanticJson,
                actualSemanticJson = actualJson,
            )
        }
    }

    private fun evaluateLegacyV1AckLocked(state: SessionState, ack: PiConfigAck): PiConfigAckEvent {
        val stamp = state.legacyStampsByTask[ack.taskName]
            ?: return PiConfigAckEvent.WrongInstance(
                sessionId = state.sessionId,
                ack = ack,
                reason = "Unknown legacy taskName '${ack.taskName}' in session=${state.sessionId}",
            )
        val previous = state.settledLegacyTasks[ack.taskName]
        if (previous != null) {
            val conflicting = !acksEquivalent(previous, ack)
            return PiConfigAckEvent.Duplicate(
                stamp = stamp,
                ack = ack,
                conflicting = conflicting,
                reason = if (conflicting) "Conflicting duplicate v1 ACK for ${ack.taskName}" else "Duplicate v1 ACK for ${ack.taskName}",
            )
        }
        return try {
            PiPipelineDeepMerger.verifyAckOrThrow(stamp, ack)
            state.settledLegacyTasks[ack.taskName] = ack
            PiConfigAckEvent.Verified(
                stamp = stamp,
                ack = ack,
                requestedJson = stamp.requestedJson,
                expectedSemanticJson = stamp.expectedSemanticJson,
                actualSemanticJson = "",
            )
        } catch (mismatch: PiConfigAckMismatchException) {
            state.settledLegacyTasks[ack.taskName] = ack
            PiConfigAckEvent.Rejected(
                stamp = stamp,
                ack = ack,
                errorCode = mismatch.errorCode,
                reason = mismatch.message ?: "PI V2 ConfigAck verification failed",
                requestedJson = stamp.requestedJson,
                expectedSemanticJson = stamp.expectedSemanticJson,
                actualSemanticJson = "",
            )
        }
    }

    private fun advanceExpectedSequenceLocked(state: SessionState) {
        val next = state.stampsByKey.entries
            .asSequence()
            .filter { (key, stamp) ->
                stamp.expectsAck && key !in state.settledAcks && key !in state.preActionTerminatedKeys
            }
            .map { it.key.sequence }
            .minOrNull()
        if (next != null) {
            state.nextExpectedSequence = next
        } else {
            val maxSeq = state.stampsByKey.keys.maxOfOrNull { it.sequence } ?: 0
            state.nextExpectedSequence = maxSeq + 1
        }
    }

    private fun acksEquivalent(a: PiConfigAck, b: PiConfigAck): Boolean =
        a.appliedConfigHash == b.appliedConfigHash &&
            a.semanticHash == b.semanticHash &&
            a.accepted == b.accepted &&
            a.rejectCode == b.rejectCode &&
            a.ortAllowSpinningDisabled == b.ortAllowSpinningDisabled &&
            a.actualValues == b.actualValues

    private fun dispatchEvent(
        state: SessionState,
        event: PiConfigAckEvent,
        hardRejectHandlers: List<(PiConfigAckEvent) -> Unit>,
    ) {
        state.onEvent(event)
        if (event.hardReject) {
            for (handler in hardRejectHandlers) {
                runCatching { handler(event) }
            }
        }
    }
}
