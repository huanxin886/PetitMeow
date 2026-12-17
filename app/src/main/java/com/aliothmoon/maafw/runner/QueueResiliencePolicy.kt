package com.aliothmoon.maafw.runner

/**
 * 队列容错策略配置（Issue #20）：默认关闭（[continueOnFailure] = false），完全保持既有严格中断语义。
 * 开启后允许单个任务失败时继续调度队列后续任务（如「关闭游戏 → 启动游戏」自恢复链），
 * 但受连续失败次数熔断上限 [maxConsecutiveFailures] 严格约束，且绝不绕过用户手动停止或显示代次失效。
 */
data class QueueResilienceConfig(
    val continueOnFailure: Boolean = false,
    val maxConsecutiveFailures: Int = DEFAULT_MAX_CONSECUTIVE_FAILURES,
) {
    val effectiveMaxConsecutiveFailures: Int
        get() = maxConsecutiveFailures.coerceIn(MIN_CONSECUTIVE_FAILURES, MAX_CONSECUTIVE_FAILURES)

    companion object {
        const val DEFAULT_MAX_CONSECUTIVE_FAILURES = 3
        const val MIN_CONSECUTIVE_FAILURES = 1
        const val MAX_CONSECUTIVE_FAILURES = 10
    }
}

sealed interface QueueResilienceAction {
    /** 未启用容错继续，沿用默认派发策略。 */
    data object DefaultPolicy : QueueResilienceAction

    /** 当前任务成功或已重置连续失败计数，正常继续。 */
    data object ResetAndContinue : QueueResilienceAction

    /** 单个任务失败被跳过并记录，允许继续执行后续任务。 */
    data class ContinueAfterFailure(
        val taskName: String,
        val consecutiveFailures: Int,
        val maxConsecutiveFailures: Int,
    ) : QueueResilienceAction

    /** 达到连续失败熔断阈值，强制中止剩余队列防止死循环空转。 */
    data class TripCircuitBreaker(
        val consecutiveFailures: Int,
        val maxConsecutiveFailures: Int,
        val failedTasks: List<String>,
    ) : QueueResilienceAction
}

/**
 * 单轮队列容错状态追踪器（非跨轮持久化）。
 */
class QueueResilienceTracker(
    private val config: QueueResilienceConfig = QueueResilienceConfig(),
) {
    var consecutiveFailures: Int = 0
        private set

    var circuitBreakerTripped: Boolean = false
        private set

    private val _skippedFailedTasks = mutableListOf<String>()
    val skippedFailedTasks: List<String> get() = _skippedFailedTasks.toList()

    /**
     * 在单任务结算后评估是否允许继续调度后续任务。
     * 用户主动取消或显示代次失效时，调用方不得放行继续。
     */
    fun onTaskSettled(
        outcome: TaskOutcomeWire,
        userCancelled: Boolean,
        displayInvalid: Boolean,
    ): QueueResilienceAction {
        if (!config.continueOnFailure || userCancelled || displayInvalid) {
            return QueueResilienceAction.DefaultPolicy
        }
        return when (TaskOutcome.fromWire(outcome.outcome)) {
            TaskOutcome.SUCCEEDED -> {
                consecutiveFailures = 0
                QueueResilienceAction.ResetAndContinue
            }

            TaskOutcome.FAILED,
            TaskOutcome.RESULT_MISSING,
            -> {
                consecutiveFailures += 1
                _skippedFailedTasks += outcome.taskName
                val cap = config.effectiveMaxConsecutiveFailures
                if (consecutiveFailures >= cap) {
                    circuitBreakerTripped = true
                    QueueResilienceAction.TripCircuitBreaker(
                        consecutiveFailures = consecutiveFailures,
                        maxConsecutiveFailures = cap,
                        failedTasks = _skippedFailedTasks.toList(),
                    )
                } else {
                    QueueResilienceAction.ContinueAfterFailure(
                        taskName = outcome.taskName,
                        consecutiveFailures = consecutiveFailures,
                        maxConsecutiveFailures = cap,
                    )
                }
            }

            else -> QueueResilienceAction.DefaultPolicy
        }
    }

    /** 构造供运行摘要/日志标注的跳过失败任务列表摘要；无跳过记录时返回 null。 */
    fun formatSkippedSummary(): String? {
        if (_skippedFailedTasks.isEmpty()) return null
        val joined = _skippedFailedTasks.joinToString(", ")
        return if (circuitBreakerTripped) {
            "skipped_failed=[$joined] (circuit_breaker_tripped=$consecutiveFailures/${config.effectiveMaxConsecutiveFailures})"
        } else {
            "skipped_failed=[$joined]"
        }
    }
}
