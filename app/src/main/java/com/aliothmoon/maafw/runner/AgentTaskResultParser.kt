package com.aliothmoon.maafw.runner

import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.longOrNull

/**
 * C++ Agent `@@PETIT:TASK_RESULT@@`（与原子结果文件）双向兼容解析器与幂等去重器。
 *
 * 兼容两套键名风格：
 * - 历史 camelCase（`success` / `errorCode` / `lastStage` / `executionId` / `taskInstanceId` / `worldReady` / `message`）；
 * - M1 统一 `ProtocolEmitter` snake_case（`action` / `ok` / `error_code` / `stage` / `maturity` / `detail` / `repeat_count` / `fallback`）。
 *
 * 同时提供同一 `(executionId, taskInstanceId, taskAttempt)` 下细粒度业务回执优先于外层通用兜底回执的幂等合并规则。
 */
internal object AgentTaskResultParser {

    private val GENERIC_FALLBACK_ERROR_CODES = setOf(
        ObservabilityErrorCode.TASK_INTERNAL_ERROR,
        ObservabilityErrorCode.RUNNER_FRAMEWORK_FAILED,
        RunErrorCode.FRAMEWORK_TASK_FAILED,
    )

    private val GENERIC_STAGE_NAMES = setOf(
        "wrapper",
        "fallback",
        "completed",
        "failed",
        "done",
        "finish",
        "finished",
        "action",
        "run",
        "task",
    )

    private val GENERIC_MESSAGES = setOf(
        "ok",
        "success",
        "succeeded",
        "failed",
        "error",
        "fallback",
        "wrapper_fallback",
    )

    private val FALLBACK_SOURCES = setOf(
        "wrapper",
        "fallback",
        "outer_fallback",
        "default_wrapper",
    )

    /** 解析 `@@PETIT:TASK_RESULT@@` 后继 JSON 或落盘回执 JSON；非法或空对象返回 `null`。 */
    fun parseJson(rawJson: String): AgentTaskResultWire? {
        val trimmed = rawJson.trim()
        if (trimmed.isEmpty()) return null
        val obj = runCatching {
            runPlanWireJson.parseToJsonElement(trimmed) as? JsonObject
        }.getOrNull() ?: return null
        if (obj.isEmpty()) return null

        val executionId = obj.stringOf("executionId", "execution_id").orEmpty()
        val taskInstanceId = obj.stringOf("taskInstanceId", "task_instance_id").orEmpty()
        val taskAttempt = obj.intOf("taskAttempt", "task_attempt") ?: 0
        val displayGeneration = obj.longOf("displayGeneration", "display_generation") ?: 0L
        val action = obj.stringOf("action", "task", "task_name").orEmpty()
        val outcome = obj.stringOf("outcome").orEmpty()
        val explicitSuccess = obj.boolOf("success", "ok")
        val errorCode = obj.stringOf("errorCode", "error_code")?.takeIf(String::isNotBlank)
        val lastStage = obj.stringOf("lastStage", "last_stage", "stage")?.takeIf(String::isNotBlank)
        val detail = obj.stringOf("detail")?.takeIf(String::isNotBlank)
        val message = obj.stringOf("message")?.takeIf(String::isNotBlank) ?: detail.orEmpty()
        val domain = obj.stringOf("domain")?.takeIf(String::isNotBlank)
        val maturity = obj.stringOf("maturity")?.takeIf(String::isNotBlank)
        val repeatCount = obj.intOf("repeatCount", "repeat_count")?.takeIf { it > 0 }
        val source = obj.stringOf("source")?.trim()?.lowercase()
        val isFallback = obj.boolOf("isFallback", "is_fallback", "fallback")
            ?: (source != null && source in FALLBACK_SOURCES)
        val requestedEp = obj.stringOf("requestedEp", "requested_ep")?.takeIf(String::isNotBlank)
        val actualEp = obj.stringOf("actualEp", "actual_ep", "activeEp", "active_ep", "ep")?.takeIf(String::isNotBlank)

        // 拒绝与任务回执完全无关的任意 JSON 对象
        val hasRecognizedField = executionId.isNotBlank() ||
            taskInstanceId.isNotBlank() ||
            action.isNotBlank() ||
            explicitSuccess != null ||
            outcome.isNotBlank() ||
            errorCode != null
        if (!hasRecognizedField) return null

        val success = explicitSuccess ?: outcome.equals(TaskOutcome.SUCCEEDED.name, ignoreCase = true)
        return AgentTaskResultWire(
            schemaVersion = obj.intOf("schemaVersion", "schema_version") ?: 1,
            executionId = executionId,
            taskInstanceId = taskInstanceId,
            taskAttempt = taskAttempt,
            displayGeneration = displayGeneration,
            action = action,
            success = success,
            worldReady = obj.boolOf("worldReady", "world_ready") ?: false,
            outcome = outcome,
            errorCode = errorCode,
            lastStage = lastStage,
            stopRequested = obj.boolOf("stopRequested", "stop_requested") ?: false,
            elapsedMs = obj.longOf("elapsedMs", "elapsed_ms"),
            hudConfirmed = obj.boolOf("hudConfirmed", "hud_confirmed") ?: false,
            startClicks = obj.intOf("startClicks", "start_clicks") ?: 0,
            enterClicks = obj.intOf("enterClicks", "enter_clicks") ?: 0,
            popupsDismissed = obj.intOf("popupsDismissed", "popups_dismissed") ?: 0,
            message = message,
            domain = domain,
            maturity = maturity,
            detail = detail,
            repeatCount = repeatCount,
            isFallback = isFallback,
            requestedEp = requestedEp,
            actualEp = actualEp,
        )
    }

    /**
     * 解析并校验回执所属任务作用域：
     * 1. 若回执显式携带 `executionId` 或 `taskInstanceId`，严格保留原作用域（缺失任一则拒绝，绝不篡改防跨轮/过期污染）；
     * 2. 若回执省略全部作用域 ID（C++ 轻量 `ProtocolEmitter` 直发），仅当 [allowUnscopedBinding] 为真、
     *    `action` 精确匹配当前活跃任务的 `entry` 或 `taskName` 且 `displayGeneration` 未冲突时，才绑定到当前活跃任务。
     */
    fun bindToActiveTask(
        parsed: AgentTaskResultWire,
        activeTask: ActiveTaskDescriptorWire?,
        allowUnscopedBinding: Boolean = true,
    ): AgentTaskResultWire? {
        if (parsed.executionId.isNotBlank() || parsed.taskInstanceId.isNotBlank()) {
            if (parsed.executionId.isBlank() || parsed.taskInstanceId.isBlank()) return null
            val resolvedAttempt = when {
                parsed.taskAttempt > 0 -> parsed.taskAttempt
                activeTask != null &&
                    activeTask.executionId == parsed.executionId &&
                    activeTask.taskInstanceId == parsed.taskInstanceId -> activeTask.taskAttempt
                else -> parsed.taskAttempt
            }
            return if (resolvedAttempt == parsed.taskAttempt) parsed else parsed.copy(taskAttempt = resolvedAttempt)
        }
        if (!allowUnscopedBinding) return null
        val active = activeTask ?: return null
        if (parsed.action.isBlank()) return null
        val actionMatches = parsed.action.equals(active.entry, ignoreCase = true) ||
            parsed.action.equals(active.taskName, ignoreCase = true)
        if (!actionMatches) return null
        if (parsed.displayGeneration > 0L && active.displayGeneration > 0L &&
            parsed.displayGeneration != active.displayGeneration
        ) {
            return null
        }
        return parsed.copy(
            executionId = active.executionId,
            taskInstanceId = active.taskInstanceId,
            taskAttempt = if (parsed.taskAttempt > 0) parsed.taskAttempt else active.taskAttempt,
            displayGeneration = if (parsed.displayGeneration > 0L) parsed.displayGeneration else active.displayGeneration,
        )
    }

    /**
     * 同任务尝试代次下的幂等去重：
     * 1. 先按语义优先级保护真实业务硬失败（非 `isFallback` 且 `!success` 且非仅 `isDegradableOnly` 告警码的硬失败，
     *    严格高于一切 `success=true` / 仅降级告警 / 外层兜底回执）；
     * 2. 同语义级别内按具体度评分择优；同等级保留先到达回执，并无损补全缺失元数据（`repeatCount` 仅在双方结局一致时合并）。
     */
    fun chooseMoreSpecificReceipt(
        existing: AgentTaskResultWire?,
        incoming: AgentTaskResultWire,
    ): AgentTaskResultWire {
        if (existing == null) return incoming
        val existingTier = semanticPriority(existing)
        val incomingTier = semanticPriority(incoming)
        val incomingWins = when {
            incomingTier != existingTier -> incomingTier > existingTier
            else -> specificityScore(incoming) > specificityScore(existing)
        }
        return if (incomingWins) {
            mergeAuxiliaryMetadata(primary = incoming, secondary = existing)
        } else {
            mergeAuxiliaryMetadata(primary = existing, secondary = incoming)
        }
    }

    internal fun semanticPriority(r: AgentTaskResultWire): Int = when {
        !r.isFallback && !r.success && !ObservabilityErrorCode.isDegradableOnly(r.errorCode) -> 3
        !r.isFallback -> 2
        !r.success -> 1
        else -> 0
    }

    internal fun specificityScore(r: AgentTaskResultWire): Int {
        var score = if (r.isFallback) -100 else 0
        val code = r.errorCode?.takeIf(String::isNotBlank)
        if (code != null) {
            score += if (code in GENERIC_FALLBACK_ERROR_CODES) 15 else 45
        }
        val text = (r.detail ?: r.message).trim()
        if (!r.success && (code != null || text.isNotEmpty())) {
            score += 20
        }
        if (r.worldReady || r.hudConfirmed || r.startClicks > 0 || r.enterClicks > 0 || r.popupsDismissed > 0) {
            score += 30
        }
        val stage = r.lastStage?.trim()
        if (!stage.isNullOrEmpty()) {
            score += if (stage.lowercase() in GENERIC_STAGE_NAMES) 4 else 15
        }
        if (text.isNotEmpty() && text.lowercase() !in GENERIC_MESSAGES) {
            score += 12
        }
        if (!r.domain.isNullOrBlank()) score += 2
        if (!r.maturity.isNullOrBlank()) score += 4
        if (r.repeatCount != null && r.repeatCount > 1) score += 6
        if (r.elapsedMs != null) score += 3
        if (r.outcome.isNotBlank()) score += 2
        return score
    }

    private fun mergeAuxiliaryMetadata(
        primary: AgentTaskResultWire,
        secondary: AgentTaskResultWire,
    ): AgentTaskResultWire {
        val mergedRepeat = if (primary.success == secondary.success) {
            primary.repeatCount?.takeIf { it > 1 }
                ?: secondary.repeatCount?.takeIf { it > 1 }
                ?: primary.repeatCount
        } else {
            primary.repeatCount
        }
        return primary.copy(
            action = primary.action.ifBlank { secondary.action },
            domain = primary.domain?.takeIf(String::isNotBlank) ?: secondary.domain?.takeIf(String::isNotBlank),
            maturity = primary.maturity?.takeIf(String::isNotBlank) ?: secondary.maturity?.takeIf(String::isNotBlank),
            elapsedMs = primary.elapsedMs ?: secondary.elapsedMs,
            repeatCount = mergedRepeat,
            requestedEp = primary.requestedEp?.takeIf(String::isNotBlank)
                ?: secondary.requestedEp?.takeIf(String::isNotBlank),
            actualEp = primary.actualEp?.takeIf(String::isNotBlank)
                ?: secondary.actualEp?.takeIf(String::isNotBlank),
        )
    }

    private fun JsonObject.primitiveOf(vararg keys: String): JsonPrimitive? {
        for (key in keys) {
            val elem = this[key] ?: continue
            if (elem is JsonNull) continue
            if (elem is JsonPrimitive) return elem
        }
        return null
    }

    private fun JsonObject.stringOf(vararg keys: String): String? {
        val p = primitiveOf(*keys) ?: return null
        return if (p.isString) p.content else null
    }

    private fun JsonObject.boolOf(vararg keys: String): Boolean? {
        val p = primitiveOf(*keys) ?: return null
        return p.booleanOrNull ?: when (p.content.trim().lowercase()) {
            "true" -> true
            "false" -> false
            else -> null
        }
    }

    private fun JsonObject.intOf(vararg keys: String): Int? = primitiveOf(*keys)?.intOrNull

    private fun JsonObject.longOf(vararg keys: String): Long? = primitiveOf(*keys)?.longOrNull
}
