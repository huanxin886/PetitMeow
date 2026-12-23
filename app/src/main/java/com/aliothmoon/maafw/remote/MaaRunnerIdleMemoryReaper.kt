package com.aliothmoon.maafw.remote

import com.aliothmoon.maafw.memory.MemoryTrimTier
import com.aliothmoon.maafw.memory.classifyMemoryTrimLevel
import java.io.Closeable
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledExecutorService
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit

/**
 * 特权进程收到跨进程 `trimMemory(level)` 时的分级回收动作。
 */
internal enum class RemoteTrimAction {
    /** 忽略（任务运行中，或系统压力级别低于回收阈值） */
    NONE,

    /** 释放 Tasker 与全部 Agent（卸载全部 ORT Session 与 SingleWorkerExecutor），保留 Resource 与 Controller */
    RELEASE_AGENTS,

    /** 紧急内存压力：按顺序全量释放 Tasker → Agents → Controller → Resource */
    RELEASE_ALL,
}

/**
 * 结合任务运行态与 [classifyMemoryTrimLevel] 判定特权侧的内存回收动作。
 *
 * 活跃任务运行期间（`isRunning == true`）一律返回 [RemoteTrimAction.NONE]，
 * 严禁在执行中途强拆原生句柄或卸载正在推理的 ORT 会话。
 */
internal fun classifyRemoteTrimAction(level: Int, isRunning: Boolean): RemoteTrimAction {
    if (isRunning) return RemoteTrimAction.NONE
    return when (classifyMemoryTrimLevel(level)) {
        MemoryTrimTier.NONE -> RemoteTrimAction.NONE
        MemoryTrimTier.LIGHT, MemoryTrimTier.MODERATE -> RemoteTrimAction.RELEASE_AGENTS
        MemoryTrimTier.CRITICAL -> RemoteTrimAction.RELEASE_ALL
    }
}

/**
 * [MaaRunner] 空闲 Agent / ORT 会话 TTL 自动回收调度器。
 *
 * 并发与防竞态设计：
 * - 通过单调递增的 `generation` 代次号彻底防护 ABA 竞态：每次新任务启动递增代次并立即取消挂起的定时任务；
 * - [onRunFinished] 仅在 `gen` 仍匹配当前代次且未关闭时安排延迟 [idleTtlMs] 的回调；
 * - 定时器到期触发前及调用方 `worker` 线程真正执行卸载前，均经 [isCurrentGeneration] 二次校验，
 *   防止迟到的空闲回调误拆新一轮热会话；
 * - [close] 置位关闭、取消挂起任务并立即关闭自有守护定时器，保证零线程泄漏。
 */
internal class MaaRunnerIdleMemoryReaper(
    private val idleTtlMs: Long = DEFAULT_IDLE_TTL_MS,
    scheduler: ScheduledExecutorService? = null,
) : Closeable {

    init {
        require(idleTtlMs > 0L) { "idleTtlMs must be > 0, got $idleTtlMs" }
    }

    private val ownsScheduler: Boolean = scheduler == null
    private val executor: ScheduledExecutorService = scheduler ?: Executors.newSingleThreadScheduledExecutor { target ->
        Thread(target, "maa-runner-idle-reaper").apply { isDaemon = true }
    }

    private val lock = Any()
    private var generation: Long = 0L
    private var closed: Boolean = false
    private var pendingTask: ScheduledFuture<*>? = null

    /** 当前代次快照（供 `trimMemory` 跨线程投递至 `worker` 后校验是否已被新一轮任务抢占）。 */
    fun currentGeneration(): Long = synchronized(lock) { generation }

    /** 校验指定 [gen] 是否仍为当前最新代次且调度器未关闭。 */
    fun isCurrentGeneration(gen: Long): Boolean = synchronized(lock) { !closed && generation == gen }

    /** 新任务启动时调用：原子递增代次并立即取消当前待执行的空闲定时任务。 */
    fun onRunStarted(): Long = synchronized(lock) {
        cancelPendingLocked()
        generation += 1L
        generation
    }

    /**
     * 任务结束进入空闲后调用：仅当 [gen] 仍匹配当前代次且未关闭时安排延迟 [idleTtlMs] 触发 [onIdleTimeout]。
     * 返回 `true` 表示定时任务已安排，`false` 表示因代次已过期、已关闭或调度器拒绝而跳过。
     */
    fun onRunFinished(gen: Long, onIdleTimeout: (Long) -> Unit): Boolean {
        synchronized(lock) {
            if (closed || generation != gen) return false
            cancelPendingLocked()
            val task = runCatching {
                executor.schedule(
                    {
                        val shouldFire = synchronized(lock) {
                            if (closed || generation != gen) {
                                false
                            } else {
                                pendingTask = null
                                true
                            }
                        }
                        if (shouldFire) {
                            onIdleTimeout(gen)
                        }
                    },
                    idleTtlMs,
                    TimeUnit.MILLISECONDS,
                )
            }.getOrNull() ?: return false
            pendingTask = task
            return true
        }
    }

    /** 取消当前待执行的空闲定时任务（不递增代次）。 */
    fun cancelPending() {
        synchronized(lock) {
            cancelPendingLocked()
        }
    }

    /**
     * 代次敏感取消：仅当调度器未关闭且当前代次仍等于 [gen] 时取消挂起的空闲定时任务。
     * 返回 `true` 表示代次匹配并完成清理，`false` 表示已跨代或已关闭（绝不误杀新一轮 TTL 定时器）。
     */
    fun cancelPendingIfGeneration(gen: Long): Boolean = synchronized(lock) {
        if (closed || generation != gen) return false
        cancelPendingLocked()
        true
    }

    /** 调度器是否已关闭（便于单测断言销毁闭环）。 */
    val isClosed: Boolean
        get() = synchronized(lock) { closed }

    /** 内部定时器是否已关闭（仅用于单测核查零线程泄漏）。 */
    internal val isSchedulerShutdown: Boolean
        get() = executor.isShutdown

    override fun close() {
        synchronized(lock) {
            if (closed) return
            closed = true
            cancelPendingLocked()
        }
        if (ownsScheduler) {
            executor.shutdownNow()
        }
    }

    private fun cancelPendingLocked() {
        pendingTask?.cancel(false)
        pendingTask = null
    }

    companion object {
        /** 默认空闲 90 秒后自动释放 ORT 会话与 Agent；热窗口内再次启动继续命中热复用。 */
        const val DEFAULT_IDLE_TTL_MS: Long = 90_000L
    }
}
