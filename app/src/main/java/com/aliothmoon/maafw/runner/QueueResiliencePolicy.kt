package com.aliothmoon.maafw.runner

import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.longOrNull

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

/**
 * 队列级启动主世界短路与 L4 受控重启自愈策略（冻结进单轮 [RunPlan] / [RunPlanPayload]）。
 *
 * - [autoRelaunchEnabled] 严格默认关闭，由用户在「设置 → 任务」显式开启（触控失效/游戏异常重启恢复）；
 * - [autoRelaunchOnUnexpectedTaskFailure] 默认关闭，由用户手动开启（非手动停止导致的任务意外失败也尝试重启恢复）；
 * - [autoRelaunchMaxAttempts] 钳位在 `1..5`（与 [AppRelaunchRecoveryGuard] 预算上下界一致）；
 * - [autoRelaunchResetAttemptsOnRecovery] 默认关闭，开启后仅在重启进服并稳定正常运行满 60 秒或任务成功后重置已用次数；
 * - [skipStartAppWhenInWorld] 默认开启，在后台虚拟屏主世界就绪时 2 秒只读探针短路重复启动。
 */
data class AppRecoveryPolicyConfig(
    val autoRelaunchEnabled: Boolean = false,
    val autoRelaunchMaxAttempts: Int = DEFAULT_MAX_RELAUNCH_ATTEMPTS,
    val skipStartAppWhenInWorld: Boolean = true,
    val autoRelaunchOnUnexpectedTaskFailure: Boolean = false,
    val autoRelaunchResetAttemptsOnRecovery: Boolean = false,
) {
    val effectiveMaxRelaunchAttempts: Int
        get() = clampMaxAttempts(autoRelaunchMaxAttempts)

    /** 任一重启恢复触发开关（触控/异常重启 或 意外任务失败）开启时允许进入 L4 守卫裁决。 */
    val anyAutoRelaunchEnabled: Boolean
        get() = autoRelaunchEnabled || autoRelaunchOnUnexpectedTaskFailure

    companion object {
        const val DEFAULT_MAX_RELAUNCH_ATTEMPTS = 1
        const val MIN_RELAUNCH_ATTEMPTS = 1
        const val MAX_RELAUNCH_ATTEMPTS = 5

        fun clampMaxAttempts(raw: Int): Int =
            raw.coerceIn(MIN_RELAUNCH_ATTEMPTS, MAX_RELAUNCH_ATTEMPTS)

        fun parseMaxAttempts(raw: String): Int =
            raw.toIntOrNull()?.let(::clampMaxAttempts) ?: DEFAULT_MAX_RELAUNCH_ATTEMPTS
    }
}

/**
 * 解析 `RemoteService.getInputRecoveryDiagnosticsJson()`（AIDL #132）返回的 L1–L4 恢复诊断快照。
 * 兼容旧版特权进程空串或缺失字段，解析失败安全回落保守默认值（不触发误重启）。
 */
data class InputRecoveryDiagnosticsSnapshot(
    val l1ToL3LastResult: String = "",
    val l1ToL3CircuitBroken: Boolean = false,
    val l1ToL3RecoveryCount: Long = 0L,
    val l1ToL3ThrottledCount: Long = 0L,
    val l1ToL3CircuitBreakCount: Long = 0L,
    val lastDirectFailureSecurityException: Boolean = false,
    val consecutiveDirectFailures: Int = 0,
    val shellFallbackDenied: Boolean = false,
    val l4TriggerCount: Long = 0L,
    val l4LastTriggerElapsedMs: Long = -1L,
    val l4LastReason: String = "",
    val l4RecreatedVd: Boolean = false,
    val l4PrevDisplayGeneration: Long = 0L,
    val l4NewDisplayGeneration: Long = 0L,
    val lastAppStartFirstFrameMs: Long = -1L,
    val lastAppStartOutcome: String = "",
    val needsVirtualDisplayRecreate: Boolean = false,
    val inColdStartWindow: Boolean = false,
) {
    companion object {
        fun parseJson(rawJson: String?): InputRecoveryDiagnosticsSnapshot {
            val trimmed = rawJson?.trim().orEmpty()
            if (trimmed.isEmpty()) return InputRecoveryDiagnosticsSnapshot()
            val obj = runCatching {
                runPlanWireJson.parseToJsonElement(trimmed) as? JsonObject
            }.getOrNull() ?: return InputRecoveryDiagnosticsSnapshot()
            return InputRecoveryDiagnosticsSnapshot(
                l1ToL3LastResult = obj.readString("l1ToL3LastResult"),
                l1ToL3CircuitBroken = obj.readBoolean("l1ToL3CircuitBroken"),
                l1ToL3RecoveryCount = obj.readLong("l1ToL3RecoveryCount"),
                l1ToL3ThrottledCount = obj.readLong("l1ToL3ThrottledCount"),
                l1ToL3CircuitBreakCount = obj.readLong("l1ToL3CircuitBreakCount"),
                lastDirectFailureSecurityException = obj.readBoolean("lastDirectFailureSecurityException"),
                consecutiveDirectFailures = obj.readInt("consecutiveDirectFailures"),
                shellFallbackDenied = obj.readBoolean("shellFallbackDenied"),
                l4TriggerCount = obj.readLong("l4TriggerCount"),
                l4LastTriggerElapsedMs = obj.readLong("l4LastTriggerElapsedMs", -1L),
                l4LastReason = obj.readString("l4LastReason"),
                l4RecreatedVd = obj.readBoolean("l4RecreatedVd"),
                l4PrevDisplayGeneration = obj.readLong("l4PrevDisplayGeneration"),
                l4NewDisplayGeneration = obj.readLong("l4NewDisplayGeneration"),
                lastAppStartFirstFrameMs = obj.readLong("lastAppStartFirstFrameMs", -1L),
                lastAppStartOutcome = obj.readString("lastAppStartOutcome"),
                needsVirtualDisplayRecreate = obj.readBoolean("needsVirtualDisplayRecreate"),
                inColdStartWindow = obj.readBoolean("inColdStartWindow"),
            )
        }
    }
}

/**
 * 解析 `RemoteService.relaunchTargetAppForRecovery(...)`（AIDL #134）的结构化结果。
 */
data class L4RelaunchResult(
    val ok: Boolean = false,
    val recreatedVd: Boolean = false,
    val displayId: Int = -1,
    val prevDisplayGeneration: Long = 0L,
    val newDisplayGeneration: Long = 0L,
    val firstFrameMs: Long = -1L,
    val errorCode: String = "",
    val detail: String = "",
) {
    companion object {
        fun parseJson(rawJson: String?): L4RelaunchResult {
            val trimmed = rawJson?.trim().orEmpty()
            if (trimmed.isEmpty()) {
                return L4RelaunchResult(
                    ok = false,
                    errorCode = RunErrorCode.APP_LAUNCH_FAILED,
                    detail = "empty_relaunch_response",
                )
            }
            val obj = runCatching {
                runPlanWireJson.parseToJsonElement(trimmed) as? JsonObject
            }.getOrNull() ?: return L4RelaunchResult(
                ok = false,
                errorCode = RunErrorCode.APP_LAUNCH_FAILED,
                detail = "malformed_relaunch_response",
            )
            return L4RelaunchResult(
                ok = obj.readBoolean("ok"),
                recreatedVd = obj.readBoolean("recreatedVd"),
                displayId = obj.readInt("displayId", -1),
                prevDisplayGeneration = obj.readLong("prevDisplayGeneration"),
                newDisplayGeneration = obj.readLong("newDisplayGeneration"),
                firstFrameMs = obj.readLong("firstFrameMs", -1L),
                errorCode = obj.readString("errorCode"),
                detail = obj.readString("detail"),
            )
        }
    }
}

/** 宿主执行端向 [SharedTaskQueueExecutor] 提供的 L4 运行期观测快照。 */
data class RecoveryRuntimeSnapshot(
    val displayId: Int = 0,
    val watchdogAppDied: Boolean = false,
    val diagnostics: InputRecoveryDiagnosticsSnapshot = InputRecoveryDiagnosticsSnapshot(),
    val sensitiveScreenActive: Boolean = false,
    val inColdStartWindow: Boolean = false,
    val securityExceptionOrShizukuLost: Boolean = false,
    val staleFrameBlocked: Boolean = false,
    val userCancelled: Boolean = false,
    val failureStopCode: String? = null,
    val failureStopReason: String? = null,
)

private fun JsonObject.readPrimitive(key: String): JsonPrimitive? {
    val elem = this[key] ?: return null
    if (elem is JsonNull) return null
    return elem as? JsonPrimitive
}

private fun JsonObject.readString(key: String, default: String = ""): String {
    val elem = this[key] ?: return default
    if (elem is JsonNull) return default
    return (elem as? JsonPrimitive)?.content ?: elem.toString()
}

private fun JsonObject.readBoolean(key: String, default: Boolean = false): Boolean {
    val p = readPrimitive(key) ?: return default
    return p.booleanOrNull ?: when (p.content.trim().lowercase()) {
        "true" -> true
        "false" -> false
        else -> default
    }
}

private fun JsonObject.readInt(key: String, default: Int = 0): Int =
    readPrimitive(key)?.intOrNull ?: default

private fun JsonObject.readLong(key: String, default: Long = 0L): Long =
    readPrimitive(key)?.longOrNull ?: default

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
