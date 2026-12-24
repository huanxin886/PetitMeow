package com.aliothmoon.maafw.runner

import java.util.concurrent.ConcurrentHashMap

/**
 * 接收 C++ Agent 标定完任务开始点后通过 `@@PETIT:METRIC@@` 发出的自动复位事件
 *（`event="start_point_calibrated"`），立即通知对应运行会话将「初始化导航点」开关写回 `off`。
 */
object StartPointOptionResetBus {

    private val handlers = ConcurrentHashMap<String, (taskName: String, optionName: String, value: String) -> Unit>()

    fun register(
        executionId: String,
        handler: (taskName: String, optionName: String, value: String) -> Unit,
    ) {
        if (executionId.isBlank()) return
        handlers[executionId] = handler
    }

    fun unregister(executionId: String) {
        if (executionId.isBlank()) return
        handlers.remove(executionId)
    }

    fun onMetricPayload(payload: ParsedMetricPayload, executionId: String?): Boolean {
        if (payload.extras["event"] != "start_point_calibrated") return false
        val optionName = payload.extras["reset_option"]?.trim().orEmpty()
        if (optionName.isEmpty()) return false
        val taskName = payload.extras["task_name"]?.trim().orEmpty()
        val resetValue = payload.extras["reset_value"]?.trim().orEmpty().ifEmpty { "off" }
        val targetHandler = executionId?.let { handlers[it] } ?: handlers.values.firstOrNull()
        targetHandler?.invoke(taskName, optionName, resetValue)
        return true
    }
}
