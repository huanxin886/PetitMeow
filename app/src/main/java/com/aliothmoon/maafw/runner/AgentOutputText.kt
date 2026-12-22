package com.aliothmoon.maafw.runner

import io.github.huanxin886.petitmeow.core.ops.RiskPopupCircuitBreaker
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger

/**
 * agent 写给用户看的一行：有的 agent 拿不到 Context 发 focus，就直接往 stdout 打 HTML
 * （MaaEnd go-service 的分辨率警告、任务失败提示都是这样）。MXU 对 agent 输出同样按富文本渲染
 *
 * 只认常见的 HTML 标签，不认任意 `<x>`：C++ 日志里的 `vector<int>`、Python traceback 的 `<module>`
 * 都会撞上宽松的写法。带 ANSI 转义的是终端日志，交给原来的配色那条路
 */
internal fun isUserFacingAgentLine(line: String): Boolean =
    '\u001B' !in line && USER_FACING_TAG.containsMatchIn(line)

private val USER_FACING_TAG = Regex(
    "<(span|br|b|i|u|s|a|p|div|font|strong|em|del|small|big|sub|sup|code|pre|hr|img|ul|ol|li|h[1-6]|" +
        "table|thead|tbody|tr|td|th|style)\\b[^>]*>",
    RegexOption.IGNORE_CASE,
)

/** 整批都是写给用户看的行 */
internal val RunnerEvent.AgentOutput.isUserFacing: Boolean
    get() = line.lineSequence().all(::isUserFacingAgentLine)

internal data class ParsedAgentContext(
    val roundIndex: Int? = null,
    val opStage: String? = null,
) {
    val hasAny: Boolean get() = roundIndex != null || !opStage.isNullOrBlank()
}

internal data class ParsedAgentLine(
    val kind: RunLogKind,
    val text: String,
    val roundIndex: Int? = null,
    val opStage: String? = null,
)

private const val CTX_PREFIX = "[ctx "
private const val CTX_MAX_HEADER_END = 128
private const val MAX_ROUND_INDEX = 9_999_999
private val SAFE_CTX_STAGE_RE = Regex("^[A-Za-z0-9_.:-]{1,48}$")

private val LOG_LEVELS = mapOf(
    "DBG" to RunLogKind.Debug, "DEBUG" to RunLogKind.Debug,
    "INFO" to RunLogKind.Info, "OK" to RunLogKind.Success,
    "WARN" to RunLogKind.Warning, "WARNING" to RunLogKind.Warning,
    "ERR" to RunLogKind.Error, "ERROR" to RunLogKind.Error,
)

/**
 * 解析并剥离 C++ 结构化日志机器上下文头 `[ctx r=<n> s=<stage>] `（支持仅 `r=`、仅 `s=` 或两者同时出现）。
 * 若头部不合法、出现重复键或不含任何合法键值则保留原文，避免误吞普通人类日志。
 */
internal fun stripStructuredContextPrefix(body: String): Pair<String, ParsedAgentContext?> {
    if (!body.startsWith(CTX_PREFIX)) return body to null
    val end = body.indexOf("] ", startIndex = CTX_PREFIX.length)
    if (end !in (CTX_PREFIX.length + 2)..CTX_MAX_HEADER_END) return body to null
    val headerContent = body.substring(CTX_PREFIX.length, end).trim()
    if (headerContent.isEmpty()) return body to null

    var roundIndex: Int? = null
    var opStage: String? = null
    for (token in headerContent.split(' ')) {
        if (token.isEmpty()) continue
        when {
            token.startsWith("r=") -> {
                if (roundIndex != null) return body to null
                val parsed = token.substring(2).toIntOrNull() ?: return body to null
                if (parsed !in 0..MAX_ROUND_INDEX) return body to null
                roundIndex = parsed
            }
            token.startsWith("s=") -> {
                if (opStage != null) return body to null
                val stage = token.substring(2)
                if (!SAFE_CTX_STAGE_RE.matches(stage)) return body to null
                opStage = stage
            }
            else -> return body to null
        }
    }
    if (roundIndex == null && opStage == null) return body to null
    val cleanBody = body.substring(end + 2).trimStart()
    return cleanBody to ParsedAgentContext(roundIndex = roundIndex, opStage = opStage)
}

/** 仅识别完整的行首等级标记；未知标签保留原文作为普通文本显示。 */
internal fun parseLogLevelMarker(line: String): ParsedAgentLine? {
    if (!line.startsWith('[')) return null
    val end = line.indexOf("] ")
    if (end !in 2..8) return null
    val kind = LOG_LEVELS[line.substring(1, end).uppercase()] ?: return null
    val rawText = line.substring(end + 2).trimStart().ifBlank { return null }
    val (cleanText, ctx) = stripStructuredContextPrefix(rawText)
    if (cleanText.isBlank()) return null
    return ParsedAgentLine(kind, cleanText, ctx?.roundIndex, ctx?.opStage)
}

internal fun parseStructuredAgentLine(line: String): ParsedAgentLine? {
    if ('\n' in line || '\r' in line || !line.startsWith("@@PETIT:")) return null
    val end = line.indexOf("@@ ", startIndex = 8)
    if (end !in 10..15) return null
    val kind = LOG_LEVELS[line.substring(8, end)] ?: return null
    val body = line.substring(end + 3).trimStart().ifBlank { return null }
    // 兼容旧版 native agent 把 [DBG] 包成 INFO 的输出；显式 WARN/ERR 优先级更高。
    if (kind == RunLogKind.Info) parseLogLevelMarker(body)?.let { return it }
    val (cleanBody, ctx) = stripStructuredContextPrefix(body)
    if (cleanBody.isBlank()) return null
    return ParsedAgentLine(kind, cleanBody, ctx?.roundIndex, ctx?.opStage)
}

private fun isStructuredLine(line: String): Boolean =
    line.trimStart().startsWith(AgentResultChannel.TASK_RESULT_PREFIX) ||
        parseStructuredAgentLine(line) != null ||
        isPetitMetricLine(line) ||
        isPetitGalleryLine(line) ||
        PiPipelineDeepMerger.isConfigAckLine(line) ||
        RiskPopupCircuitBreaker.isExplicitRiskLine(line)

/**
 * 特权进程按窗口攒批，一批里可能前一行是终端日志、后一行就是写给用户看的 HTML 或结构化进度行，
 * 渲染与归档都不同：每条结构化行单独拆成一条，HTML 行与普通日志也各自成组
 */
internal fun RunnerEvent.AgentOutput.splitUserFacing(): List<RunnerEvent.AgentOutput> {
    val lines = line.lines()
    val hasStructured = !fromStderr && lines.any(::isStructuredLine)
    val hasHtml = lines.any(::isUserFacingAgentLine)
    if (lines.size == 1 || (!hasStructured && !hasHtml)) return listOf(this)
    val parts = mutableListOf<RunnerEvent.AgentOutput>()
    var i = 0
    while (i < lines.size) {
        if (!fromStderr && isStructuredLine(lines[i])) {
            parts += RunnerEvent.AgentOutput(lines[i], fromStderr = false)
            i++
            continue
        }
        val html = isUserFacingAgentLine(lines[i])
        val start = i
        i++
        while (
            i < lines.size &&
            !(!fromStderr && isStructuredLine(lines[i])) &&
            isUserFacingAgentLine(lines[i]) == html
        ) {
            i++
        }
        parts += RunnerEvent.AgentOutput(lines.subList(start, i).joinToString("\n"), fromStderr)
    }
    return parts
}
