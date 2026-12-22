package io.github.huanxin886.petitmeow.core.logging

import kotlinx.serialization.Serializable

/**
 * 跨模块统一不可变关联上下文（纯 Kotlin，零 Android 依赖）。
 *
 * 供 Phase U1 跨端结构化日志与 Phase U2 遥测耗时追踪共享同一关联标识口径，
 * 避免各模块重复定义零散的 session / execution / task / span 上下文字段。
 */
@Serializable
data class TraceContext(
    val appSessionId: String = OBSERVABILITY_UNKNOWN,
    val executionId: String? = null,
    val taskName: String? = null,
    val taskInstanceId: String? = null,
    val taskAttempt: Int? = null,
    val roundIndex: Int = UNSET_ROUND_INDEX,
    val opStage: String? = null,
    val traceId: String? = null,
    val spanId: String? = null,
    val errorCode: String? = null,
) {
    fun withTask(
        taskName: String?,
        taskInstanceId: String? = this.taskInstanceId,
        taskAttempt: Int? = this.taskAttempt,
    ): TraceContext = copy(
        taskName = taskName,
        taskInstanceId = taskInstanceId,
        taskAttempt = taskAttempt,
    )

    fun withStage(
        opStage: String?,
        roundIndex: Int = this.roundIndex,
    ): TraceContext = copy(
        opStage = opStage,
        roundIndex = roundIndex,
    )

    fun withSpan(
        traceId: String? = this.traceId,
        spanId: String? = this.spanId,
    ): TraceContext = copy(
        traceId = traceId,
        spanId = spanId,
    )

    fun withError(errorCode: String?): TraceContext = copy(errorCode = errorCode)

    companion object {
        const val UNSET_ROUND_INDEX: Int = -1
        val EMPTY: TraceContext = TraceContext()
    }
}
