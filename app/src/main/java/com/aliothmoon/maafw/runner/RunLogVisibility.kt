package com.aliothmoon.maafw.runner

/** 仅用于本地运行日志显示过滤；绝不传给录盘、导出或诊断收集路径。 */
data class RunLogVisibility(
    val debug: Boolean = false,
    val info: Boolean = true,
    val warn: Boolean = true,
) {
    fun allows(level: LogSeverityFilter): Boolean = when (level) {
        LogSeverityFilter.DEBUG -> debug
        LogSeverityFilter.INFO -> info
        LogSeverityFilter.WARN -> warn
        // 错误与任务完成结果即使三个开关全关也始终保留可见。
        else -> true
    }

    fun withLevel(level: LogSeverityFilter, enabled: Boolean): RunLogVisibility = when (level) {
        LogSeverityFilter.DEBUG -> copy(debug = enabled)
        LogSeverityFilter.INFO -> copy(info = enabled)
        LogSeverityFilter.WARN -> copy(warn = enabled)
        else -> this
    }

    fun encode(): String = "v1:" + listOf(debug, info, warn).joinToString("") { if (it) "1" else "0" }

    companion object {
        /** 首次升级未显式配置时，仅继承一次旧版 debugMode 偏好。 */
        fun decode(raw: String?, legacyDebug: Boolean = false): RunLogVisibility {
            if (raw.isNullOrBlank()) return RunLogVisibility(debug = legacyDebug)
            if (!raw.startsWith("v1:") || raw.length != 6 || raw.drop(3).any { it != '0' && it != '1' }) {
                return RunLogVisibility()
            }
            return RunLogVisibility(raw[3] == '1', raw[4] == '1', raw[5] == '1')
        }
    }
}

/** Debug 日志走全量缓冲独立配额，不会挤出正常进度条目。 */
fun RunLogSnapshot.visibleLines(policy: RunLogVisibility, progressOnly: Boolean): List<RunLogEntry> {
    val base = if (progressOnly && !policy.debug) progress else all
    return base.filter { entry ->
        val level = entry.kind.toSeverityFilter()
        policy.allows(level) && (!progressOnly || entry.isEssential || level == LogSeverityFilter.DEBUG)
    }
}

/** 旧归档文件曾把调试行存为 Info + "[DBG]" 或 Verbose；仅在视图投影时归一化，不改写原归档。 */
fun List<RunSessionRecord.Line>.visibleHistory(policy: RunLogVisibility): List<RunSessionRecord.Line> =
    projectHistory(policy).visible

data class RunLogHistoryProjection(
    val source: List<RunSessionRecord.Line>,
    val visible: List<RunSessionRecord.Line>,
    val originalByDisplay: Map<RunSessionRecord.Line, RunSessionRecord.Line>,
)

fun List<RunSessionRecord.Line>.projectHistory(policy: RunLogVisibility): RunLogHistoryProjection {
    val originals = java.util.IdentityHashMap<RunSessionRecord.Line, RunSessionRecord.Line>(size)
    val source = map { line ->
        val legacy = if (line.kind == RunLogKind.Info && line.task == null) parseLogLevelMarker(line.text) else null
        val display = if (legacy == null) line else line.copy(kind = legacy.kind, text = legacy.text)
        originals[display] = line
        display
    }
    return RunLogHistoryProjection(source, source.filter { policy.allows(it.kind.toSeverityFilter()) }, originals)
}

val RunLogKind.displayLabel: String
    get() = when (toSeverityFilter()) {
        LogSeverityFilter.DEBUG -> "Debug"
        LogSeverityFilter.INFO -> "Info"
        LogSeverityFilter.WARN -> "Warn"
        LogSeverityFilter.SUCCESS -> "OK"
        LogSeverityFilter.ERROR -> "Error"
        LogSeverityFilter.ALL -> ""
    }
