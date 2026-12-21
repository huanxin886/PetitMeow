package com.aliothmoon.maafw.stats

import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeoutOrNull

/**
 * #1147 单场收获快照同步协调器：
 * - 单调提交游标（commitCursor）按 `(accountId, dayKey, scene, sessionId)` 去重并检测缺口（gap）；
 * - 过期响应防护（generation 令牌 + 3s 读取超时保护），防止旧读覆盖新态；
 * - 停机收尾三段补读（0ms / 300ms / 1500ms），重启或释放时自动取消；
 * - 按 `runId` 精确绑定单场快照（含 06:00 跨日切分片段选择）。
 */
enum class CommitAcceptResult {
    ACCEPTED,
    GAP_DETECTED,
    STALE_IGNORED,
}

data class CommitCursorKey(
    val accountId: String,
    val dayKey: String,
    val scene: String,
    val sessionId: String,
)

class HarvestSnapshotCoordinator(
    private val readTimeoutMs: Long = DEFAULT_READ_TIMEOUT_MS,
    private val stopSettlementDelaysMs: List<Long> = DEFAULT_STOP_SETTLEMENT_DELAYS_MS,
) {
    private val generationCounter = AtomicLong(0L)
    private val cursorRevisions = ConcurrentHashMap<CommitCursorKey, Long>()
    private val lock = Any()
    private var stopSettlementJob: Job? = null

    /** 开启一次快照读取并递增代际令牌；过期响应可通过 [isCurrent] 丢弃。 */
    fun beginFetch(): Long = generationCounter.incrementAndGet()

    /** 当前代际令牌。 */
    fun currentGeneration(): Long = generationCounter.get()

    /** 校验某次读取响应是否仍对应最新代际。 */
    fun isCurrent(generation: Long): Boolean = generation == generationCounter.get()

    /** 主动使所有在途旧读取失效（例如切换账号、清空或新任务启动）。 */
    fun invalidatePendingFetches(): Long = generationCounter.incrementAndGet()

    /**
     * 带超时与代际防护的快照读取包装：超时或响应过期时返回 `null`，绝不回写旧快照。
     */
    suspend fun <T> fetchWithGuard(
        timeoutMs: Long = readTimeoutMs,
        block: suspend () -> T,
    ): T? {
        val gen = beginFetch()
        val result = withTimeoutOrNull(timeoutMs.coerceAtLeast(1L)) { block() } ?: return null
        return if (isCurrent(gen)) result else null
    }

    /**
     * 消费一条账本提交通知，按单调 revision 去重并检测跳号缺口。
     * - 首次见到该 session 或 `revision == prev + 1` -> [CommitAcceptResult.ACCEPTED]
     * - `revision > prev + 1` -> 更新游标并返回 [CommitAcceptResult.GAP_DETECTED]（调用方应触发全量重读）
     * - `revision <= prev` -> 忽略并返回 [CommitAcceptResult.STALE_IGNORED]
     */
    fun acceptCommit(
        event: HarvestSessionCommitEvent,
        accountId: String = AccountScopedStats.DEFAULT_ACCOUNT_KEY,
    ): CommitAcceptResult {
        if (event.revision <= 0L) return CommitAcceptResult.STALE_IGNORED
        val normalizedAccount = accountId.trim().ifEmpty { AccountScopedStats.DEFAULT_ACCOUNT_KEY }
        val key = CommitCursorKey(
            accountId = normalizedAccount,
            dayKey = event.dayKey,
            scene = event.scene,
            sessionId = event.sessionId,
        )
        var outcome = CommitAcceptResult.ACCEPTED
        cursorRevisions.compute(key) { _, prev ->
            when {
                prev == null -> {
                    outcome = CommitAcceptResult.ACCEPTED
                    event.revision
                }
                event.revision <= prev -> {
                    outcome = CommitAcceptResult.STALE_IGNORED
                    prev
                }
                event.revision > prev + 1L -> {
                    outcome = CommitAcceptResult.GAP_DETECTED
                    event.revision
                }
                else -> {
                    outcome = CommitAcceptResult.ACCEPTED
                    event.revision
                }
            }
        }
        return outcome
    }

    /** 查询某 session 游标当前已确认的最大 revision。 */
    fun lastCommittedRevision(key: CommitCursorKey): Long? = cursorRevisions[key]

    /** 重置全部游标并使在途读取失效。 */
    fun reset() {
        cancelStopSettlement()
        cursorRevisions.clear()
        invalidatePendingFetches()
    }

    /**
     * 调度任务停机后的三段补读（默认 0ms / 300ms / 1500ms），确保尾部异步落盘被 UI 捕获。
     * 再次调度或调用 [cancelStopSettlement] 会自动取消前序未完成的补读任务。
     */
    fun scheduleStopSettlement(
        scope: CoroutineScope,
        onReread: suspend (attemptIndex: Int) -> Unit,
    ): Job {
        synchronized(lock) {
            stopSettlementJob?.cancel()
            val job = scope.launch {
                var elapsed = 0L
                for ((idx, targetDelay) in stopSettlementDelaysMs.withIndex()) {
                    val waitMs = (targetDelay - elapsed).coerceAtLeast(0L)
                    if (waitMs > 0L) delay(waitMs)
                    elapsed = maxOf(elapsed, targetDelay)
                    onReread(idx)
                }
            }
            stopSettlementJob = job
            return job
        }
    }

    /** 取消正在进行的停机补读（例如新任务启动或页面销毁）。 */
    fun cancelStopSettlement() {
        synchronized(lock) {
            stopSettlementJob?.cancel()
            stopSettlementJob = null
        }
    }

    companion object {
        const val DEFAULT_READ_TIMEOUT_MS: Long = 3_000L
        val DEFAULT_STOP_SETTLEMENT_DELAYS_MS: List<Long> = listOf(0L, 300L, 1_500L)

        /**
         * 从收获场次列表中按 `runId` 精确选取单场主记录（按追加顺序优先取最新片）。
         * 若不存在匹配 `runId` 的记录则返回 `null`。
         */
        fun selectHarvestRunSession(
            sessions: List<HarvestSessionRecord>,
            runId: String?,
        ): HarvestSessionRecord? {
            val target = runId?.trim().orEmpty()
            if (target.isEmpty()) return null
            return sessions.lastOrNull { it.runId == target }
        }

        /**
         * 从钓鱼场次列表中按 `runId` 精确选取单场主记录（按追加顺序优先取最新片）。
         */
        fun selectFishingRunSession(
            sessions: List<FishingSessionRecord>,
            runId: String?,
        ): FishingSessionRecord? {
            val target = runId?.trim().orEmpty()
            if (target.isEmpty()) return null
            return sessions.lastOrNull { it.runId == target }
        }
    }
}
