package com.aliothmoon.maafw.runner

/**
 * 特权进程转发前的回调白名单：拦截 `Node.NextList.*`、`Node.RecognitionNode.*`、`Node.ActionNode.*` 等
 * 未被 App 侧消费的高频事件，避免无意义跨 Binder 唤醒后台进程。
 *
 * 相比上游，本仓额外保留 `Node.Recognition.`、`Node.Action.`、`Node.WaitFreezes.` 以支撑
 * Phase H3 原生 Pipeline 耗时遥测（`TelemetryStdoutRouter`）；新增回调消费方时须同步补录。
 */
object CallbackFilter {

    private val CONSUMED_PREFIXES = listOf(
        "Resource.Loading.",
        "Controller.Action.",
        "Tasker.Task.",
        "Node.PipelineNode.",
        "Node.Recognition.",
        "Node.Action.",
        "Node.WaitFreezes.",
    )

    fun isConsumed(message: String, detailsJson: String): Boolean =
        message.isEmpty() ||
            CONSUMED_PREFIXES.any(message::startsWith) ||
            FocusParser.parse(message, detailsJson) != null
}
