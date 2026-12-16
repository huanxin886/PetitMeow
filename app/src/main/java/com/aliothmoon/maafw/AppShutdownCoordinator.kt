package com.aliothmoon.maafw

import android.os.Process
import com.aliothmoon.maafw.privileged.RemoteServiceManager
import timber.log.Timber
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

/**
 * 应用划卡退出（`onTaskRemoved`）与未捕获闪退的统一优雅停机协调器。
 *
 * 设计约束：
 * 1. [shuttingDown] 原子防重入并同步对外暴露 [isShuttingDown]，供 `RemoteServiceManager`、
 *    `ShizukuDownMonitor`、`ProcessForensics`、`McpServerManager` 与前台服务在停机窗口内
 *    严禁触发自动重连、重启 FGS 或误记特权进程异常死亡取证；
 * 2. 仅关闭运行期 MCP HTTP Server 释放端口，绝不改写持久化 `McpSettingsStore.enabled`；
 * 3. `shutdownForTaskRemoved` 串行逐项有界执行并最终终结当前进程；
 *    `emergencyShutdownOnCrash` 在独立守护线程内并发限时执行 1~4 步并 `join(timeoutMs)`，
 *    绝不抛异常覆盖原始崩溃堆栈，也不主动 `exitProcess`（交由系统默认 handler 正常崩退）。
 */
object AppShutdownCoordinator {

    const val DEFAULT_TASK_REMOVED_TIMEOUT_MS: Long = 2_000L
    const val DEFAULT_CRASH_TIMEOUT_MS: Long = 1_500L
    const val DEFAULT_PROGRAMMATIC_COLLAPSE_GRACE_MS: Long = 2_000L

    private const val MIN_TIMEOUT_MS: Long = 100L
    private const val MIN_FGS_STOP_BUDGET_MS: Long = 50L
    private const val STEP_WEIGHT_RUNNER: Int = 25
    private const val STEP_WEIGHT_MCP: Int = 20
    private const val STEP_WEIGHT_REMOTE: Int = 35
    private const val STEP_WEIGHT_OVERLAYS: Int = 15
    private const val STEP_WEIGHT_FGS: Int = 5
    private const val STEP_WEIGHT_TOTAL: Int =
        STEP_WEIGHT_RUNNER + STEP_WEIGHT_MCP + STEP_WEIGHT_REMOTE + STEP_WEIGHT_OVERLAYS + STEP_WEIGHT_FGS

    /**
     * 运行期组件停机句柄集合；测试可通过 [resetForTest] 注入替身（含无副作用 [exitAction]）。
     */
    data class RuntimeHooks(
        val stopRunner: () -> Unit = {},
        val stopMcpRuntime: () -> Unit = {},
        val shutdownRemote: (timeoutMs: Long) -> Unit = { budget ->
            RemoteServiceManager.shutdownAndUnbind(budget)
        },
        val stopOverlaysAndNotifications: () -> Unit = {},
        val stopForegroundServices: () -> Unit = {},
        val exitAction: () -> Unit = { Process.killProcess(Process.myPid()) },
    )

    private val shuttingDown = AtomicBoolean(false)
    private val hooksRef = AtomicReference(RuntimeHooks())
    private val activeShutdownThread = AtomicReference<Thread?>(null)
    private val programmaticCollapseDepth = AtomicInteger(0)
    // 使用 nullable 哨兵 + nanoTime 差值比较，规避 System.nanoTime() 负值与 64 位回绕导致永久抑制划卡退出
    private val programmaticCollapseUntilNanos = AtomicReference<Long?>(null)

    /** 停机期间恒为 `true`，各重连/保活/取证路径必须据此立即早退。 */
    val isShuttingDown: Boolean
        get() = shuttingDown.get()

    /**
     * 程序主动折叠 UI（如 `CollapseAfterRunHook` 将任务退回后台）期间为 `true`：
     * 防止系统异步投递的 `Service.onTaskRemoved()` 误判为用户划卡退出而强杀进程与虚拟屏。
     */
    val isProgrammaticCollapseActive: Boolean
        get() {
            if (programmaticCollapseDepth.get() > 0) return true
            val until = programmaticCollapseUntilNanos.get() ?: return false
            return (until - System.nanoTime()) > 0L
        }

    /** 包裹程序主动收起 UI 的执行段，并在退出后保留短暂宽限窗吸收异步任务回调。 */
    suspend fun <T> runDuringProgrammaticCollapse(
        graceMs: Long = DEFAULT_PROGRAMMATIC_COLLAPSE_GRACE_MS,
        block: suspend () -> T,
    ): T {
        programmaticCollapseDepth.incrementAndGet()
        try {
            return block()
        } finally {
            val graceNanos = TimeUnit.MILLISECONDS.toNanos(graceMs.coerceAtLeast(0L))
            val until = System.nanoTime() + graceNanos
            programmaticCollapseUntilNanos.updateAndGet { prev ->
                if (prev != null && (prev - until) > 0L) prev else until
            }
            programmaticCollapseDepth.decrementAndGet()
        }
    }

    /** 由 [MaaFwApp] 在启动阶段注册运行期停机回调。 */
    fun registerRuntimeHooks(hooks: RuntimeHooks) {
        hooksRef.set(hooks)
    }

    /**
     * 用户从最近任务划掉 App 卡片时的优雅停机入口。
     *
     * 在调用线程立即置位 [isShuttingDown] 阻断重连，随后在后台有界线程串行执行：
     * 1. 停止在途自动化任务并释放触点；
     * 2. 关闭运行期 MCP HTTP Server（保留持久化 `enabled`）；
     * 3. 远程 `stopVirtualDisplay()` + `destroy()` 并解绑特权进程；
     * 4. 撤除悬浮窗与屏保；
     * 5. 停止前台服务并调用 [RuntimeHooks.exitAction] 终结当前进程。
     */
    fun shutdownForTaskRemoved(
        reason: String,
        timeoutMs: Long = DEFAULT_TASK_REMOVED_TIMEOUT_MS,
    ) {
        if (isProgrammaticCollapseActive) {
            Timber.i(
                "AppShutdownCoordinator: task-removed shutdown suppressed during programmatic collapse (reason=%s)",
                reason,
            )
            return
        }
        if (!shuttingDown.compareAndSet(false, true)) {
            Timber.i("AppShutdownCoordinator: duplicate task-removed shutdown ignored (reason=%s)", reason)
            return
        }
        Timber.i("AppShutdownCoordinator: starting task-removed shutdown (reason=%s, timeoutMs=%d)", reason, timeoutMs)
        val hooks = hooksRef.get()
        val totalBudgetMs = timeoutMs.coerceAtLeast(MIN_TIMEOUT_MS)
        val deadlineNanos = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(totalBudgetMs)
        val worker = Thread({
            try {
                executeTaskRemovedPipeline(hooks, totalBudgetMs, deadlineNanos)
            } catch (t: Throwable) {
                Timber.w(t, "AppShutdownCoordinator: unexpected error in task-removed shutdown")
            } finally {
                // Always trigger FGS stop with a bounded minimum window even if earlier steps exhausted totalBudgetMs.
                runStepBoundedAlways(
                    name = "stop-fgs",
                    budgetMs = remainingMs(deadlineNanos),
                    minBudgetMs = MIN_FGS_STOP_BUDGET_MS,
                ) {
                    hooks.stopForegroundServices()
                }
                runCatching { hooks.exitAction() }
                    .onFailure { Timber.w(it, "AppShutdownCoordinator: exitAction failed") }
            }
        }, "app-task-removed-shutdown").apply {
            isDaemon = false
        }
        activeShutdownThread.set(worker)
        worker.start()
    }

    /**
     * `CrashHandler.uncaughtException` 在落盘 `crash_*.txt` 之后调用的紧急停机入口。
     *
     * 在独立守护线程内并发限时执行停任务、关 MCP、停虚拟屏与销毁特权进程，
     * 严格 `join(timeoutMs)` 后返回，绝不抛出异常覆盖原始崩溃堆栈，也不调用 [RuntimeHooks.exitAction]。
     */
    fun emergencyShutdownOnCrash(
        reason: String,
        timeoutMs: Long = DEFAULT_CRASH_TIMEOUT_MS,
    ) {
        if (!shuttingDown.compareAndSet(false, true)) {
            Timber.i("AppShutdownCoordinator: duplicate crash shutdown ignored (reason=%s)", reason)
            return
        }
        runCatching {
            Timber.w("AppShutdownCoordinator: starting crash emergency shutdown (reason=%s, timeoutMs=%d)", reason, timeoutMs)
            val hooks = hooksRef.get()
            val totalBudgetMs = timeoutMs.coerceAtLeast(MIN_TIMEOUT_MS)
            val coordinator = Thread({
                executeCrashPipeline(hooks, totalBudgetMs)
            }, "app-crash-shutdown").apply {
                isDaemon = true
                start()
            }
            coordinator.join(totalBudgetMs)
            if (coordinator.isAlive) {
                Timber.w(
                    "AppShutdownCoordinator: crash shutdown exceeded %dms, handing off to system handler",
                    totalBudgetMs,
                )
            }
        }.onFailure { err ->
            Timber.w(err, "AppShutdownCoordinator: crash shutdown guard caught failure")
        }
    }

    private fun executeTaskRemovedPipeline(hooks: RuntimeHooks, totalBudgetMs: Long, deadlineNanos: Long) {
        // Reserve weighted budget for downstream steps including FGS stop so a hanging step cannot starve later steps.
        val runnerBudget = stepBudgetMs(
            deadlineNanos = deadlineNanos,
            totalBudgetMs = totalBudgetMs,
            futureWeight = STEP_WEIGHT_MCP + STEP_WEIGHT_REMOTE + STEP_WEIGHT_OVERLAYS + STEP_WEIGHT_FGS,
        )
        runStepBounded("stop-runner", runnerBudget) {
            hooks.stopRunner()
        }

        val mcpBudget = stepBudgetMs(
            deadlineNanos = deadlineNanos,
            totalBudgetMs = totalBudgetMs,
            futureWeight = STEP_WEIGHT_REMOTE + STEP_WEIGHT_OVERLAYS + STEP_WEIGHT_FGS,
        )
        runStepBounded("stop-mcp", mcpBudget) {
            hooks.stopMcpRuntime()
        }

        val remoteBudget = stepBudgetMs(
            deadlineNanos = deadlineNanos,
            totalBudgetMs = totalBudgetMs,
            futureWeight = STEP_WEIGHT_OVERLAYS + STEP_WEIGHT_FGS,
        )
        runStepBounded("shutdown-remote", remoteBudget) {
            hooks.shutdownRemote(remoteBudget)
        }

        val overlayBudget = stepBudgetMs(
            deadlineNanos = deadlineNanos,
            totalBudgetMs = totalBudgetMs,
            futureWeight = STEP_WEIGHT_FGS,
        )
        runStepBounded("stop-overlays", overlayBudget) {
            hooks.stopOverlaysAndNotifications()
        }
    }

    private fun executeCrashPipeline(hooks: RuntimeHooks, totalBudgetMs: Long) {
        val deadlineNanos = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(totalBudgetMs)
        val remoteBudgetMs = (totalBudgetMs * 70L / 100L).coerceAtLeast(50L)

        // 崩溃窗口时间极短且可能存在单步持锁死锁，1~4 步通过独立守护线程并发清理
        val workers = listOf(
            spawnDaemonStep("crash-stop-runner") { hooks.stopRunner() },
            spawnDaemonStep("crash-stop-mcp") { hooks.stopMcpRuntime() },
            spawnDaemonStep("crash-shutdown-remote") { hooks.shutdownRemote(remoteBudgetMs) },
        )
        for (worker in workers) {
            val remainingMs = remainingMs(deadlineNanos)
            if (remainingMs <= 0L) break
            runCatching { worker.join(remainingMs) }
        }
    }

    private fun spawnDaemonStep(name: String, block: () -> Unit): Thread =
        Thread({
            runCatching(block).onFailure { err ->
                Timber.w(err, "AppShutdownCoordinator: step %s failed", name)
            }
        }, "shutdown-$name").apply {
            isDaemon = true
            start()
        }

    private fun runStepBounded(name: String, budgetMs: Long, block: () -> Unit) {
        if (budgetMs <= 0L) {
            Timber.w("AppShutdownCoordinator: step %s skipped due to exhausted budget", name)
            return
        }
        val stepThread = spawnDaemonStep(name, block)
        runCatching { stepThread.join(budgetMs) }
        if (stepThread.isAlive) {
            Timber.w("AppShutdownCoordinator: step %s exceeded %dms budget, moving on", name, budgetMs)
        }
    }

    private fun runStepBoundedAlways(name: String, budgetMs: Long, minBudgetMs: Long, block: () -> Unit) {
        val effectiveBudgetMs = budgetMs.coerceAtLeast(minBudgetMs)
        val stepThread = spawnDaemonStep(name, block)
        runCatching { stepThread.join(effectiveBudgetMs) }
        if (stepThread.isAlive) {
            Timber.w("AppShutdownCoordinator: step %s exceeded %dms budget, moving on", name, effectiveBudgetMs)
        }
    }

    private fun stepBudgetMs(deadlineNanos: Long, totalBudgetMs: Long, futureWeight: Int): Long {
        val remaining = remainingMs(deadlineNanos)
        if (remaining <= 0L) return 0L
        val reserve = totalBudgetMs * futureWeight.toLong() / STEP_WEIGHT_TOTAL.toLong()
        val available = remaining - reserve
        return if (available > 0L) available else remaining.coerceAtMost(25L)
    }

    private fun remainingMs(deadlineNanos: Long): Long {
        val diffNanos = deadlineNanos - System.nanoTime()
        return if (diffNanos <= 0L) 0L else TimeUnit.NANOSECONDS.toMillis(diffNanos).coerceAtLeast(1L)
    }

    /** 仅供单元测试等待异步划卡停机线程收尾。 */
    internal fun awaitTaskRemovedForTest(timeoutMs: Long = 5_000L): Boolean {
        val worker = activeShutdownThread.get() ?: return true
        worker.join(timeoutMs)
        return !worker.isAlive
    }

    /** 仅供单元测试重置静态状态与注入测试替身。 */
    internal fun resetForTest(hooks: RuntimeHooks = RuntimeHooks()) {
        shuttingDown.set(false)
        activeShutdownThread.set(null)
        programmaticCollapseDepth.set(0)
        programmaticCollapseUntilNanos.set(null)
        hooksRef.set(hooks)
    }
}
