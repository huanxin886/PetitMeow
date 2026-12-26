package com.aliothmoon.maafw.runner

import io.github.huanxin886.petitmeow.core.json.AppJson
import com.aliothmoon.maafw.domain.SECRET_MASK
import com.aliothmoon.maafw.i18n.UiText
import io.github.huanxin886.petitmeow.core.logging.RedactionProfile
import io.github.huanxin886.petitmeow.core.logging.UnifiedRedactor
import kotlinx.serialization.ExperimentalSerializationApi
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.EnumMap
import java.util.IdentityHashMap
import java.util.Locale
import java.util.regex.PatternSyntaxException

/**
 * 纯 Kotlin 调试日志筛选、通道推断、时间戳格式化、JSON 美化与脱敏导出引擎。
 *
 * 刻意不依赖 Android Context 或 Compose，保证可在 JVM 单测与后台/列表快照 `remember` 中零开销复用；
 * 所有正则模式禁用中文裸字面量（仅允许 ASCII 与 `\uXXXX` 转义），避免触碰 i18n 门禁。
 */

/** 防御超长/恶意正则引发 ReDoS 拖死主线程 */
const val MAX_LOG_REGEX_LENGTH = 256

/** 单行高亮区间上限，避免长日志命中上千次导致 AnnotatedString 分配抖动 */
const val DEFAULT_MAX_HIGHLIGHTS = 16

private const val DEFAULT_JSON_MAX_CHARS = 8192
private const val SEARCH_DETAIL_MAX_CHARS = DEFAULT_JSON_MAX_CHARS
private const val MAX_JSON_PARSE_CHARS = 65_536
private const val DETAIL_INSPECT_LIMIT = 512
private const val REGEX_MATCH_CHAR_BUDGET = 50_000
private const val REGEX_PASS_CHAR_BUDGET = 250_000
private const val TRUNCATED_SUFFIX = "\n... (truncated)"

/** 主线程正则回溯保护：单次或整趟字符探针数超预算时立即中止并回退到 `regexError = true` */
private class RegexBudgetExceededException : RuntimeException()

private class RegexCharBudget(var remaining: Int)

private class BudgetedCharSequence(
    private val delegate: CharSequence,
    private val matchBudget: RegexCharBudget,
    private val passBudget: RegexCharBudget? = null,
) : CharSequence {
    override val length: Int get() = delegate.length

    override fun get(index: Int): Char {
        if (matchBudget.remaining-- <= 0) throw RegexBudgetExceededException()
        if (passBudget != null && passBudget.remaining-- <= 0) throw RegexBudgetExceededException()
        return delegate[index]
    }

    override fun subSequence(startIndex: Int, endIndex: Int): CharSequence =
        BudgetedCharSequence(delegate.subSequence(startIndex, endIndex), matchBudget, passBudget)

    override fun toString(): String = delegate.toString()
}

private val CLOCK_MS_FORMATTER: DateTimeFormatter =
    DateTimeFormatter.ofPattern("HH:mm:ss.SSS", Locale.US)

private val ANSI_ESCAPE_RE = Regex("""\u001B\[[0-9;?]*[ -/]*[@-~]""")

private val NAV_CHANNEL_RE = Regex(
    """(?i)(?<![A-Za-z0-9])(?:nav(?:ig\w*)?|island|map(?:ping)?|pose|astar|reprobe|waypoint|route|pathfind\w*|minimap|compass|unstuck)(?![A-Za-z0-9])""",
)

private val VISION_CHANNEL_RE = Regex(
    """(?i)(?<![A-Za-z0-9])(?:fish(?:ing)?|bite|bobber|redline|coral|onnx|ocr|template|beacon|vision|detect(?:or|ion)?|infer(?:ence)?|recogni\w*|roi|yolo|match_?template|screenshot|capture)(?![A-Za-z0-9])""",
)

private val AGENT_CHANNEL_RE = Regex(
    """(?i)(?:@@PETIT\b|(?<![A-Za-z0-9])(?:agent|go-service|stderr|traceback)(?![A-Za-z0-9]))""",
)

private val FRAMEWORK_CHANNEL_RE = Regex(
    """(?i)(?<![A-Za-z0-9])(?:callback|node|pipeline|maafw|maa_?fw|tasker|controller|resource\.loading|custom_?action|custom_?reco|malformed\s+callback)(?![A-Za-z0-9])""",
)

private val APP_CHANNEL_RE = Regex(
    """(?i)(?<![A-Za-z0-9])(?:mcp|ai|llm|assistant|settings|schedule|overlay|notification|virtual_?display|shizuku|telemetry)(?![A-Za-z0-9])""",
)

private val APP_LOG_BRACKET_LEVEL_RE = Regex(
    """(?i)\[(VERBOSE|DEBUG|INFO|WARN(?:ING)?|ERROR|FATAL|ASSERT)]""",
)

private const val APP_LOG_LEVEL_MARKER = "] "

private val LENIENT_JSON = AppJson.Lenient

@OptIn(ExperimentalSerializationApi::class)
private val PRETTY_JSON = Json {
    prettyPrint = true
    prettyPrintIndent = "  "
}

private val COMPACT_JSON = AppJson.DefaultEncoded

enum class LogSeverityFilter {
    ALL,
    DEBUG,
    INFO,
    SUCCESS,
    WARN,
    ERROR,
}

enum class LogChannel {
    AGENT,
    NAV,
    VISION,
    FRAMEWORK,
    APP,
    SYSTEM,
}

enum class LogDensityMode {
    COMFORTABLE,
    COMPACT,
    RAW_MONO,
    ;

    fun next(): LogDensityMode = when (this) {
        COMFORTABLE -> COMPACT
        COMPACT -> RAW_MONO
        RAW_MONO -> COMFORTABLE
    }
}

enum class LogTimestampMode {
    CLOCK_MS,
    DELTA_MS,
    ELAPSED,
    ;

    fun next(): LogTimestampMode = when (this) {
        CLOCK_MS -> DELTA_MS
        DELTA_MS -> ELAPSED
        ELAPSED -> CLOCK_MS
    }
}

enum class AppLogLevelFilter {
    ALL,
    VERBOSE,
    DEBUG,
    INFO,
    WARN,
    ERROR,
}

data class RunLogFilterState(
    val query: String = "",
    val useRegex: Boolean = false,
    val severity: LogSeverityFilter = LogSeverityFilter.ALL,
    val channel: LogChannel? = null,
    val density: LogDensityMode = LogDensityMode.COMFORTABLE,
    val timestampMode: LogTimestampMode = LogTimestampMode.CLOCK_MS,
    val softWrap: Boolean = true,
) {
    val hasActiveFilter: Boolean
        get() = query.isNotBlank() || severity != LogSeverityFilter.ALL || channel != null
}

data class RunLogFilterResult<T>(
    val entries: List<T>,
    val errorPositions: List<Int>,
    val totalCount: Int,
    val debugCount: Int,
    val infoCount: Int,
    val successCount: Int,
    val warnCount: Int,
    val errorCount: Int,
    val channelCounts: Map<LogChannel, Int>,
    val regexError: Boolean,
    val compiledRegex: Regex?,
)

data class IndexedAppLogLine(
    val sourceIndex: Int,
    val text: String,
    val level: AppLogLevelFilter?,
    val isContinuation: Boolean,
)

data class AppLogFilterResult(
    val lines: List<IndexedAppLogLine>,
    val errorLinePositions: List<Int>,
    val totalCount: Int,
    val verboseCount: Int,
    val debugCount: Int,
    val infoCount: Int,
    val warnCount: Int,
    val errorCount: Int,
    val regexError: Boolean,
    val compiledRegex: Regex?,
)

/** 诊断报告三路纯文本尾日志的来源流标识 */
enum class DiagnosticTailStream {
    RECENT,
    STDERR,
    AGENT_DIAG,
}

/** 诊断报告单条尾日志包装，保留原始流归属与源索引以便过滤后按卡片回拆 */
data class DiagnosticTailLine(
    val stream: DiagnosticTailStream,
    val sourceIndex: Int,
    val text: String,
    val kind: RunLogKind,
)

/** 诊断报告三路尾日志统一过滤结果：保留全量基准统计与拆分后的三路匹配行 */
data class DiagnosticTailFilterResult(
    val allLines: List<DiagnosticTailLine>,
    val recentLogs: List<String>,
    val stderrTail: List<String>,
    val agentDiagTail: List<String>,
    val errorPositions: List<Int>,
    val totalCount: Int,
    val debugCount: Int,
    val infoCount: Int,
    val successCount: Int,
    val warnCount: Int,
    val errorCount: Int,
    val channelCounts: Map<LogChannel, Int>,
    val regexError: Boolean,
    val compiledRegex: Regex?,
)

fun RunLogKind.toSeverityFilter(): LogSeverityFilter = when (this) {
    RunLogKind.Debug, RunLogKind.Verbose -> LogSeverityFilter.DEBUG
    RunLogKind.Info, RunLogKind.Agent, RunLogKind.Focus -> LogSeverityFilter.INFO
    RunLogKind.Success -> LogSeverityFilter.SUCCESS
    RunLogKind.Warning -> LogSeverityFilter.WARN
    RunLogKind.Error, RunLogKind.AgentError -> LogSeverityFilter.ERROR
}

fun RunLogKind.isErrorLevel(): Boolean =
    this == RunLogKind.Error || this == RunLogKind.AgentError

fun LogSeverityFilter.matches(kind: RunLogKind): Boolean =
    this == LogSeverityFilter.ALL || kind.toSeverityFilter() == this

/** 剥离 ANSI 终端转义序列，避免污染通道推断、脱敏正则与纯文本/JSONL 导出 */
fun stripAnsiEscapes(text: String): String =
    if ('\u001B' in text) ANSI_ESCAPE_RE.replace(text, "") else text

/** 无 Android Context 时的稳定纯文本回退（主要用于 JVM 单测与内部兜底） */
fun UiText.plainTextFallback(): String = when (this) {
    UiText.Empty -> ""
    is UiText.Verbatim -> value
    is UiText.Resource -> if (args.isEmpty()) {
        "res#$resId"
    } else {
        "res#$resId(${args.joinToString(", ") { (it as? UiText)?.plainTextFallback() ?: it.toString() }})"
    }
    is UiText.Plural -> "plural#$resId($count)"
    is UiText.Joined -> parts.joinToString(separator.plainTextFallback()) { it.plainTextFallback() }
}

/**
 * 根据日志等级、正文前缀与 `detail` 片段推断所属子系统通道。
 *
 * 未剥离的 `@@PETIT` 协议前缀直接归入 [LogChannel.AGENT]；普通 agent 输出则允许命中更细粒度的
 * [LogChannel.NAV] / [LogChannel.VISION]，未命中再回落到 [LogChannel.AGENT]。
 */
fun inferLogChannel(
    kind: RunLogKind,
    text: String,
    detail: String? = null,
    taskMark: RunLogTaskMark? = null,
): LogChannel {
    val cleanText = stripAnsiEscapes(text)
    if (cleanText.trimStart().startsWith("@@PETIT", ignoreCase = true)) {
        return LogChannel.AGENT
    }
    val detailHead = detail?.take(DETAIL_INSPECT_LIMIT)?.let(::stripAnsiEscapes).orEmpty()
    val inspect = if (detailHead.isEmpty()) cleanText else "$cleanText $detailHead"
    return when {
        NAV_CHANNEL_RE.containsMatchIn(inspect) -> LogChannel.NAV
        VISION_CHANNEL_RE.containsMatchIn(inspect) -> LogChannel.VISION
        kind == RunLogKind.Agent || kind == RunLogKind.AgentError || AGENT_CHANNEL_RE.containsMatchIn(inspect) ->
            LogChannel.AGENT
        FRAMEWORK_CHANNEL_RE.containsMatchIn(inspect) || kind == RunLogKind.Verbose || taskMark != null ->
            LogChannel.FRAMEWORK
        APP_CHANNEL_RE.containsMatchIn(inspect) -> LogChannel.APP
        else -> LogChannel.SYSTEM
    }
}

fun inferLogChannel(
    entry: RunLogEntry,
    resolvedText: String = entry.text.plainTextFallback(),
): LogChannel = inferLogChannel(entry.kind, resolvedText, entry.detail, entry.task)

fun inferLogChannel(line: RunSessionRecord.Line): LogChannel =
    inferLogChannel(line.kind, line.text, line.detail, line.task)

private data class CompiledSearch(
    val regex: Regex?,
    val regexError: Boolean,
)

private fun compileSearchSafe(query: String, useRegex: Boolean): CompiledSearch {
    if (!useRegex || query.isBlank()) return CompiledSearch(regex = null, regexError = false)
    if (query.length > MAX_LOG_REGEX_LENGTH) return CompiledSearch(regex = null, regexError = true)
    return try {
        CompiledSearch(regex = Regex(query, RegexOption.IGNORE_CASE), regexError = false)
    } catch (_: PatternSyntaxException) {
        CompiledSearch(regex = null, regexError = true)
    }
}

private fun matchesQuery(
    haystack: String,
    query: String,
    useRegex: Boolean,
    compiled: CompiledSearch,
    passBudget: RegexCharBudget? = null,
): Boolean {
    if (query.isBlank()) return true
    if (useRegex) {
        if (compiled.regexError) return true
        val regex = compiled.regex ?: return true
        val budgeted = BudgetedCharSequence(
            delegate = haystack,
            matchBudget = RegexCharBudget(REGEX_MATCH_CHAR_BUDGET),
            passBudget = passBudget,
        )
        return regex.containsMatchIn(budgeted)
    }
    return haystack.contains(query, ignoreCase = true)
}

/** 通用过滤内核：统计徽章始终基于全量基准流 [entries]，避免选中单档后其它档计数归零 */
fun <T> filterLogItems(
    entries: List<T>,
    state: RunLogFilterState,
    kindOf: (T) -> RunLogKind,
    textOf: (T) -> String,
    detailOf: (T) -> String?,
    taskMarkOf: (T) -> RunLogTaskMark?,
): RunLogFilterResult<T> {
    val compiled = compileSearchSafe(state.query, state.useRegex)
    val channelMap = EnumMap<LogChannel, Int>(LogChannel::class.java)
    LogChannel.entries.forEach { channelMap[it] = 0 }

    var debugCount = 0
    var infoCount = 0
    var successCount = 0
    var warnCount = 0
    var errorCount = 0

    val query = state.query
    var hasQuery = query.isNotBlank() && !(state.useRegex && compiled.regexError)
    var regexTimedOut = false
    val passBudget = if (state.useRegex && hasQuery) RegexCharBudget(REGEX_PASS_CHAR_BUDGET) else null

    val filtered = ArrayList<T>(entries.size)
    val errorPositions = ArrayList<Int>()
    val candidates = ArrayList<T>(entries.size)

    for (item in entries) {
        val kind = kindOf(item)
        when (kind.toSeverityFilter()) {
            LogSeverityFilter.DEBUG -> debugCount++
            LogSeverityFilter.INFO -> infoCount++
            LogSeverityFilter.SUCCESS -> successCount++
            LogSeverityFilter.WARN -> warnCount++
            LogSeverityFilter.ERROR -> errorCount++
            LogSeverityFilter.ALL -> Unit
        }
        val text = textOf(item)
        val detail = detailOf(item)
        val taskMark = taskMarkOf(item)
        val channel = inferLogChannel(kind, text, detail, taskMark)
        channelMap[channel] = (channelMap[channel] ?: 0) + 1

        if (!state.severity.matches(kind)) continue
        if (state.channel != null && channel != state.channel) continue
        candidates.add(item)
        if (hasQuery && !regexTimedOut) {
            val cleanText = stripAnsiEscapes(text)
            val cleanDetail = detail?.let { raw ->
                val bounded = if (raw.length > SEARCH_DETAIL_MAX_CHARS) raw.take(SEARCH_DETAIL_MAX_CHARS) else raw
                stripAnsiEscapes(bounded)
            }
            val matched = try {
                matchesQuery(cleanText, query, state.useRegex, compiled, passBudget) ||
                    (cleanDetail != null && matchesQuery(cleanDetail, query, state.useRegex, compiled, passBudget)) ||
                    (taskMark != null && matchesQuery(taskMark.name, query, state.useRegex, compiled, passBudget))
            } catch (_: RegexBudgetExceededException) {
                regexTimedOut = true
                hasQuery = false
                true
            }
            if (!matched) continue
        }

        if (!regexTimedOut) {
            if (kind.isErrorLevel()) {
                errorPositions.add(filtered.size)
            }
            filtered.add(item)
        }
    }

    // 正则回溯超预算时回退为全部通过级别/通道筛选的候选集，避免前半段被部分裁掉
    if (regexTimedOut) {
        filtered.clear()
        errorPositions.clear()
        for (item in candidates) {
            if (kindOf(item).isErrorLevel()) {
                errorPositions.add(filtered.size)
            }
            filtered.add(item)
        }
    }

    val effectiveRegexError = compiled.regexError || regexTimedOut
    return RunLogFilterResult(
        entries = filtered,
        errorPositions = errorPositions,
        totalCount = entries.size,
        debugCount = debugCount,
        infoCount = infoCount,
        successCount = successCount,
        warnCount = warnCount,
        errorCount = errorCount,
        channelCounts = channelMap,
        regexError = effectiveRegexError,
        compiledRegex = if (effectiveRegexError) null else compiled.regex,
    )
}

fun filterRunLogEntries(
    entries: List<RunLogEntry>,
    state: RunLogFilterState,
    textOf: (RunLogEntry) -> String = { it.text.plainTextFallback() },
): RunLogFilterResult<RunLogEntry> = filterLogItems(
    entries = entries,
    state = state,
    kindOf = RunLogEntry::kind,
    textOf = textOf,
    detailOf = RunLogEntry::detail,
    taskMarkOf = RunLogEntry::task,
)

fun filterSessionLogLines(
    lines: List<RunSessionRecord.Line>,
    state: RunLogFilterState,
): RunLogFilterResult<RunSessionRecord.Line> = filterLogItems(
    entries = lines,
    state = state,
    kindOf = RunSessionRecord.Line::kind,
    textOf = RunSessionRecord.Line::text,
    detailOf = RunSessionRecord.Line::detail,
    taskMarkOf = RunSessionRecord.Line::task,
)

private fun inferDiagnosticTailKind(line: String, stream: DiagnosticTailStream): RunLogKind = when (stream) {
    DiagnosticTailStream.STDERR -> RunLogKind.AgentError
    DiagnosticTailStream.RECENT -> when (inferPlainLineSeverity(line)) {
        AppLogLevelFilter.VERBOSE, AppLogLevelFilter.DEBUG -> RunLogKind.Debug
        AppLogLevelFilter.WARN -> RunLogKind.Warning
        AppLogLevelFilter.ERROR -> RunLogKind.Error
        AppLogLevelFilter.ALL, AppLogLevelFilter.INFO -> RunLogKind.Info
    }
    DiagnosticTailStream.AGENT_DIAG -> when (inferPlainLineSeverity(line)) {
        AppLogLevelFilter.VERBOSE, AppLogLevelFilter.DEBUG -> RunLogKind.Debug
        AppLogLevelFilter.WARN -> RunLogKind.Warning
        AppLogLevelFilter.ERROR -> RunLogKind.AgentError
        AppLogLevelFilter.ALL, AppLogLevelFilter.INFO -> RunLogKind.Agent
    }
}

/**
 * 统一过滤诊断报告的三路纯文本尾日志（`recentLogs`、`stderrTail`、`agentDiagTail`）。
 *
 * 内部委托 [filterLogItems] 复用 ReDoS 字符探针预算、ANSI 剥离与级别/通道/关键词/正则逻辑，
 * 过滤后按原来源流回拆为三组列表，确保卡片渲染与脱敏 JSONL 导出口径一致。
 */
fun filterDiagnosticTailLines(
    recentLogs: List<String>,
    stderrTail: List<String>,
    agentDiagTail: List<String> = emptyList(),
    state: RunLogFilterState = RunLogFilterState(),
): DiagnosticTailFilterResult {
    val combined = ArrayList<DiagnosticTailLine>(recentLogs.size + stderrTail.size + agentDiagTail.size)
    recentLogs.forEachIndexed { index, line ->
        combined.add(
            DiagnosticTailLine(
                stream = DiagnosticTailStream.RECENT,
                sourceIndex = index,
                text = line,
                kind = inferDiagnosticTailKind(line, DiagnosticTailStream.RECENT),
            ),
        )
    }
    stderrTail.forEachIndexed { index, line ->
        combined.add(
            DiagnosticTailLine(
                stream = DiagnosticTailStream.STDERR,
                sourceIndex = index,
                text = line,
                kind = inferDiagnosticTailKind(line, DiagnosticTailStream.STDERR),
            ),
        )
    }
    agentDiagTail.forEachIndexed { index, line ->
        combined.add(
            DiagnosticTailLine(
                stream = DiagnosticTailStream.AGENT_DIAG,
                sourceIndex = index,
                text = line,
                kind = inferDiagnosticTailKind(line, DiagnosticTailStream.AGENT_DIAG),
            ),
        )
    }

    val filtered = filterLogItems(
        entries = combined,
        state = state,
        kindOf = DiagnosticTailLine::kind,
        textOf = DiagnosticTailLine::text,
        detailOf = { null },
        taskMarkOf = { null },
    )

    val filteredRecent = ArrayList<String>()
    val filteredStderr = ArrayList<String>()
    val filteredAgentDiag = ArrayList<String>()
    for (line in filtered.entries) {
        when (line.stream) {
            DiagnosticTailStream.RECENT -> filteredRecent.add(line.text)
            DiagnosticTailStream.STDERR -> filteredStderr.add(line.text)
            DiagnosticTailStream.AGENT_DIAG -> filteredAgentDiag.add(line.text)
        }
    }

    return DiagnosticTailFilterResult(
        allLines = filtered.entries,
        recentLogs = filteredRecent,
        stderrTail = filteredStderr,
        agentDiagTail = filteredAgentDiag,
        errorPositions = filtered.errorPositions,
        totalCount = filtered.totalCount,
        debugCount = filtered.debugCount,
        infoCount = filtered.infoCount,
        successCount = filtered.successCount,
        warnCount = filtered.warnCount,
        errorCount = filtered.errorCount,
        channelCounts = filtered.channelCounts,
        regexError = filtered.regexError,
        compiledRegex = filtered.compiledRegex,
    )
}

/**
 * 解析应用错误日志单行级别：优先识别 `AppLogWriter` 的 `[timestamp] E tag: msg` 单字母格式，
 * 再兼容 `[ERROR]` / `[WARN]` 等全词方括号格式；堆栈续行返回 `null`。
 */
fun parseAppLogLineLevel(line: String): AppLogLevelFilter? {
    val marker = line.indexOf(APP_LOG_LEVEL_MARKER)
    if (marker >= 0 && line.length > marker + APP_LOG_LEVEL_MARKER.length + 1 &&
        line[marker + APP_LOG_LEVEL_MARKER.length + 1] == ' '
    ) {
        return when (line[marker + APP_LOG_LEVEL_MARKER.length]) {
            'V' -> AppLogLevelFilter.VERBOSE
            'D' -> AppLogLevelFilter.DEBUG
            'I' -> AppLogLevelFilter.INFO
            'W' -> AppLogLevelFilter.WARN
            'E', 'A', 'F' -> AppLogLevelFilter.ERROR
            else -> null
        }
    }
    val bracket = APP_LOG_BRACKET_LEVEL_RE.find(line) ?: return null
    return when (bracket.groupValues[1].uppercase(Locale.US)) {
        "VERBOSE" -> AppLogLevelFilter.VERBOSE
        "DEBUG" -> AppLogLevelFilter.DEBUG
        "INFO" -> AppLogLevelFilter.INFO
        "WARN", "WARNING" -> AppLogLevelFilter.WARN
        "ERROR", "FATAL", "ASSERT" -> AppLogLevelFilter.ERROR
        else -> null
    }
}

private fun AppLogLevelFilter.rank(): Int = when (this) {
    AppLogLevelFilter.ALL -> 0
    AppLogLevelFilter.VERBOSE -> 1
    AppLogLevelFilter.DEBUG -> 2
    AppLogLevelFilter.INFO -> 3
    AppLogLevelFilter.WARN -> 4
    AppLogLevelFilter.ERROR -> 5
}

/**
 * 过滤纯文本应用日志行。
 *
 * 堆栈续行继承最近一条带级别头行的级别，避免按 `ERROR` 筛选时把 traceback 截断；
 * 计数与 `errorLinePositions` 只统计头行，确保上/下一条错误跳转落在异常首行。
 */
fun filterAppLogLines(
    lines: List<String>,
    query: String = "",
    useRegex: Boolean = false,
    minOrExactLevel: AppLogLevelFilter = AppLogLevelFilter.ALL,
    exactLevel: Boolean = true,
): AppLogFilterResult {
    val compiled = compileSearchSafe(query, useRegex)
    var hasQuery = query.isNotBlank() && !(useRegex && compiled.regexError)
    var regexTimedOut = false
    val passBudget = if (useRegex && hasQuery) RegexCharBudget(REGEX_PASS_CHAR_BUDGET) else null

    var verboseCount = 0
    var debugCount = 0
    var infoCount = 0
    var warnCount = 0
    var errorCount = 0
    var currentHeaderLevel: AppLogLevelFilter? = null

    val result = ArrayList<IndexedAppLogLine>(lines.size)
    val errorPositions = ArrayList<Int>()
    val candidates = ArrayList<IndexedAppLogLine>(lines.size)

    lines.forEachIndexed { index, rawLine ->
        val parsed = parseAppLogLineLevel(rawLine)
        val isContinuation = parsed == null && currentHeaderLevel != null
        if (parsed != null) {
            currentHeaderLevel = parsed
            when (parsed) {
                AppLogLevelFilter.VERBOSE -> verboseCount++
                AppLogLevelFilter.DEBUG -> debugCount++
                AppLogLevelFilter.INFO -> infoCount++
                AppLogLevelFilter.WARN -> warnCount++
                AppLogLevelFilter.ERROR -> errorCount++
                AppLogLevelFilter.ALL -> Unit
            }
        }
        val effectiveLevel = parsed ?: currentHeaderLevel
        val levelMatches = when {
            minOrExactLevel == AppLogLevelFilter.ALL -> true
            effectiveLevel == null -> false
            exactLevel -> effectiveLevel == minOrExactLevel
            else -> effectiveLevel.rank() >= minOrExactLevel.rank()
        }
        if (!levelMatches) return@forEachIndexed
        val indexed = IndexedAppLogLine(
            sourceIndex = index,
            text = rawLine,
            level = effectiveLevel,
            isContinuation = isContinuation,
        )
        candidates.add(indexed)
        if (hasQuery && !regexTimedOut) {
            val matched = try {
                matchesQuery(rawLine, query, useRegex, compiled, passBudget)
            } catch (_: RegexBudgetExceededException) {
                regexTimedOut = true
                hasQuery = false
                true
            }
            if (!matched) return@forEachIndexed
        }

        if (!regexTimedOut) {
            if (parsed == AppLogLevelFilter.ERROR) {
                errorPositions.add(result.size)
            }
            result.add(indexed)
        }
    }

    if (regexTimedOut) {
        result.clear()
        errorPositions.clear()
        for (item in candidates) {
            if (!item.isContinuation && item.level == AppLogLevelFilter.ERROR) {
                errorPositions.add(result.size)
            }
            result.add(item)
        }
    }

    val effectiveRegexError = compiled.regexError || regexTimedOut
    return AppLogFilterResult(
        lines = result,
        errorLinePositions = errorPositions,
        totalCount = lines.size,
        verboseCount = verboseCount,
        debugCount = debugCount,
        infoCount = infoCount,
        warnCount = warnCount,
        errorCount = errorCount,
        regexError = effectiveRegexError,
        compiledRegex = if (effectiveRegexError) null else compiled.regex,
    )
}

/** 计算单行内需要高亮的字符区间（闭区间），跳过零宽正则命中并按 [maxMatches] 封顶 */
fun computeMatchRanges(
    text: String,
    query: String,
    useRegex: Boolean,
    compiledRegex: Regex?,
    maxMatches: Int = DEFAULT_MAX_HIGHLIGHTS,
): List<IntRange> {
    if (text.isEmpty() || query.isBlank() || maxMatches <= 0) return emptyList()
    val ranges = ArrayList<IntRange>()
    if (useRegex) {
        val regex = compiledRegex ?: return emptyList()
        val budgeted = BudgetedCharSequence(text, RegexCharBudget(REGEX_MATCH_CHAR_BUDGET))
        try {
            var match = regex.find(budgeted)
            while (match != null && ranges.size < maxMatches) {
                val range = match.range
                if (!range.isEmpty()) {
                    ranges.add(range)
                    match = match.next()
                } else {
                    val nextStart = range.first + 1
                    match = if (nextStart <= text.length) regex.find(budgeted, nextStart) else null
                }
            }
        } catch (_: RegexBudgetExceededException) {
            return emptyList()
        }
        return ranges
    }
    var start = 0
    while (start < text.length && ranges.size < maxMatches) {
        val found = text.indexOf(query, startIndex = start, ignoreCase = true)
        if (found < 0) break
        ranges.add(found until (found + query.length))
        start = found + query.length
    }
    return ranges
}

fun formatLogTimestamp(
    atMillis: Long,
    mode: LogTimestampMode,
    prevMillis: Long? = null,
    startMillis: Long? = null,
    zoneId: ZoneId = ZoneId.systemDefault(),
): String = when (mode) {
    LogTimestampMode.CLOCK_MS ->
        CLOCK_MS_FORMATTER.format(Instant.ofEpochMilli(atMillis).atZone(zoneId))

    LogTimestampMode.DELTA_MS -> {
        if (prevMillis == null) {
            "+0ms"
        } else {
            val diff = atMillis - prevMillis
            val sign = if (diff < 0L) "-" else "+"
            val abs = if (diff == Long.MIN_VALUE) Long.MAX_VALUE else kotlin.math.abs(diff)
            when {
                abs < 1_000L -> "$sign${abs}ms"
                abs < 60_000L -> String.format(Locale.US, "%s%.1fs", sign, abs / 1_000.0)
                else -> String.format(Locale.US, "%s%dm%02ds", sign, abs / 60_000L, (abs % 60_000L) / 1_000L)
            }
        }
    }

    LogTimestampMode.ELAPSED -> {
        val elapsed = (atMillis - (startMillis ?: atMillis)).coerceAtLeast(0L)
        val hours = elapsed / 3_600_000L
        val minutes = (elapsed % 3_600_000L) / 60_000L
        val seconds = (elapsed % 60_000L) / 1_000L
        val tenths = (elapsed % 1_000L) / 100L
        if (hours > 0L) {
            String.format(Locale.US, "+%d:%02d:%02d.%d", hours, minutes, seconds, tenths)
        } else {
            String.format(Locale.US, "+%02d:%02d.%d", minutes, seconds, tenths)
        }
    }
}

/**
 * 安全美化 `details_json`（支持 JSON 对象与数组）；非法 JSON 或超大文本回退为截断后的原文，绝不抛异常。
 */
fun prettyPrintJsonSafe(raw: String, maxChars: Int = DEFAULT_JSON_MAX_CHARS): String {
    if (raw.isEmpty() || maxChars <= 0) return ""
    val trimmed = raw.trim()
    if (trimmed.isEmpty()) return ""
    val parseBudget = maxOf(maxChars * 4, MAX_JSON_PARSE_CHARS)
    val looksLikeJson = (trimmed.startsWith('{') && trimmed.endsWith('}')) ||
        (trimmed.startsWith('[') && trimmed.endsWith(']'))
    if (!looksLikeJson || trimmed.length > parseBudget) {
        return truncateSafely(raw, maxChars)
    }
    val formatted = runCatching {
        val parsed = LENIENT_JSON.parseToJsonElement(trimmed)
        if (parsed is JsonObject || parsed is JsonArray) {
            PRETTY_JSON.encodeToString(JsonElement.serializer(), parsed)
        } else {
            null
        }
    }.getOrNull()
    return truncateSafely(formatted ?: raw, maxChars)
}

private fun truncateSafely(text: String, maxChars: Int): String {
    if (text.length <= maxChars) return text
    if (maxChars <= TRUNCATED_SUFFIX.length) return text.take(maxChars)
    return text.take(maxChars - TRUNCATED_SUFFIX.length) + TRUNCATED_SUFFIX
}

/**
 * 复制与导出统一脱敏入口：剥离 ANSI 转义序列后直接委托 [UnifiedRedactor]（[RedactionProfile.LOCAL_DIAG]）。
 */
fun redactLogText(
    input: String,
    dynamicSecrets: Collection<String> = emptyList(),
): String {
    if (input.isEmpty()) return input
    return UnifiedRedactor.redactText(
        input = stripAnsiEscapes(input),
        profile = RedactionProfile.LOCAL_DIAG,
        dynamicSecrets = dynamicSecrets,
        dynamicSecretMask = SECRET_MASK,
    )
}

fun formatSingleLogRedactedText(
    atMillis: Long,
    kind: RunLogKind,
    text: String,
    detail: String? = null,
    taskMark: RunLogTaskMark? = null,
    timestampMode: LogTimestampMode = LogTimestampMode.CLOCK_MS,
    prevMillis: Long? = null,
    startMillis: Long? = null,
    scrubber: (String) -> String = ::redactLogText,
    zoneId: ZoneId = ZoneId.systemDefault(),
): String {
    val ts = formatLogTimestamp(atMillis, timestampMode, prevMillis, startMillis, zoneId)
    val channel = inferLogChannel(kind, text, detail, taskMark)
    val level = kind.exportLevelTag()
    val body = scrubber(stripAnsiEscapes(text))
    val cleanDetail = detail?.takeIf(String::isNotBlank)?.let { raw ->
        scrubber(stripAnsiEscapes(raw))
    }
    return if (cleanDetail == null) {
        "[$ts] [$level] [${channel.name}] $body"
    } else {
        val indented = cleanDetail.lines().joinToString("\n") { "  $it" }
        "[$ts] [$level] [${channel.name}] $body\n$indented"
    }
}

fun formatEntriesRedactedText(
    entries: List<RunLogEntry>,
    timestampMode: LogTimestampMode = LogTimestampMode.CLOCK_MS,
    scrubber: (String) -> String = ::redactLogText,
    textOf: (RunLogEntry) -> String = { it.text.plainTextFallback() },
    zoneId: ZoneId = ZoneId.systemDefault(),
): String = formatItemsRedactedText(
    entries = entries,
    timestampMode = timestampMode,
    scrubber = scrubber,
    atMillisOf = RunLogEntry::atMillis,
    kindOf = RunLogEntry::kind,
    textOf = textOf,
    detailOf = RunLogEntry::detail,
    taskMarkOf = RunLogEntry::task,
    zoneId = zoneId,
)

fun formatSessionLinesRedactedText(
    lines: List<RunSessionRecord.Line>,
    timestampMode: LogTimestampMode = LogTimestampMode.CLOCK_MS,
    scrubber: (String) -> String = ::redactLogText,
    zoneId: ZoneId = ZoneId.systemDefault(),
): String = formatItemsRedactedText(
    entries = lines,
    timestampMode = timestampMode,
    scrubber = scrubber,
    atMillisOf = RunSessionRecord.Line::atMillis,
    kindOf = RunSessionRecord.Line::kind,
    textOf = RunSessionRecord.Line::text,
    detailOf = RunSessionRecord.Line::detail,
    taskMarkOf = RunSessionRecord.Line::task,
    zoneId = zoneId,
)

private fun <T> formatItemsRedactedText(
    entries: List<T>,
    timestampMode: LogTimestampMode,
    scrubber: (String) -> String,
    atMillisOf: (T) -> Long,
    kindOf: (T) -> RunLogKind,
    textOf: (T) -> String,
    detailOf: (T) -> String?,
    taskMarkOf: (T) -> RunLogTaskMark?,
    zoneId: ZoneId,
): String {
    if (entries.isEmpty()) return ""
    val startMillis = atMillisOf(entries.first())
    var prevMillis: Long? = null
    return buildString {
        entries.forEachIndexed { index, item ->
            val at = atMillisOf(item)
            if (index > 0) append('\n')
            append(
                formatSingleLogRedactedText(
                    atMillis = at,
                    kind = kindOf(item),
                    text = textOf(item),
                    detail = detailOf(item),
                    taskMark = taskMarkOf(item),
                    timestampMode = timestampMode,
                    prevMillis = prevMillis,
                    startMillis = startMillis,
                    scrubber = scrubber,
                    zoneId = zoneId,
                ),
            )
            prevMillis = at
        }
    }
}

/**
 * 基于未过滤全量流推导每条实时日志所属任务名（按 `Start` / 终局标记区间），
 * 避免按 `ERROR` / `WARN` 筛选后 `Start` 行被滤除导致导出的 JSONL 丢失 `task` 字段。
 */
fun inferEntryTaskNames(entries: List<RunLogEntry>): Map<Long, String> {
    if (entries.isEmpty()) return emptyMap()
    val result = HashMap<Long, String>(entries.size)
    var activeTask: String? = null
    for (entry in entries) {
        val mark = entry.task
        if (mark?.edge == RunLogTaskEdge.Start) {
            activeTask = mark.name
        }
        val effective = mark?.name ?: activeTask
        if (effective != null) {
            result[entry.id] = effective
        }
        if (mark != null && mark.edge != RunLogTaskEdge.Start) {
            activeTask = null
        }
    }
    return result
}

/** 基于历史会话全量行推导每行所属任务名（按对象引用身份索引，与详情页快照语义一致） */
fun inferSessionLineTaskNames(lines: List<RunSessionRecord.Line>): Map<RunSessionRecord.Line, String> {
    if (lines.isEmpty()) return emptyMap()
    val result = IdentityHashMap<RunSessionRecord.Line, String>(lines.size)
    var activeTask: String? = null
    for (line in lines) {
        val mark = line.task
        if (mark?.edge == RunLogTaskEdge.Start) {
            activeTask = mark.name
        }
        val effective = mark?.name ?: activeTask
        if (effective != null) {
            result[line] = effective
        }
        if (mark != null && mark.edge != RunLogTaskEdge.Start) {
            activeTask = null
        }
    }
    return result
}

fun formatEntriesRedactedJsonl(
    entries: List<RunLogEntry>,
    scrubber: (String) -> String = ::redactLogText,
    textOf: (RunLogEntry) -> String = { it.text.plainTextFallback() },
    taskByEntryId: Map<Long, String> = emptyMap(),
): String = formatItemsRedactedJsonl(
    entries = entries,
    scrubber = scrubber,
    atMillisOf = RunLogEntry::atMillis,
    kindOf = RunLogEntry::kind,
    textOf = textOf,
    detailOf = RunLogEntry::detail,
    taskMarkOf = RunLogEntry::task,
    taskOverrideOf = { taskByEntryId[it.id] },
)

fun formatSessionLinesRedactedJsonl(
    lines: List<RunSessionRecord.Line>,
    scrubber: (String) -> String = ::redactLogText,
    taskByLine: Map<RunSessionRecord.Line, String> = emptyMap(),
): String = formatItemsRedactedJsonl(
    entries = lines,
    scrubber = scrubber,
    atMillisOf = RunSessionRecord.Line::atMillis,
    kindOf = RunSessionRecord.Line::kind,
    textOf = RunSessionRecord.Line::text,
    detailOf = RunSessionRecord.Line::detail,
    taskMarkOf = RunSessionRecord.Line::task,
    taskOverrideOf = { taskByLine[it] },
)

private fun <T> formatItemsRedactedJsonl(
    entries: List<T>,
    scrubber: (String) -> String,
    atMillisOf: (T) -> Long,
    kindOf: (T) -> RunLogKind,
    textOf: (T) -> String,
    detailOf: (T) -> String?,
    taskMarkOf: (T) -> RunLogTaskMark?,
    taskOverrideOf: (T) -> String? = { null },
): String {
    if (entries.isEmpty()) return ""
    var activeTask: String? = null
    return buildString {
        entries.forEachIndexed { index, item ->
            val kind = kindOf(item)
            val text = textOf(item)
            val detail = detailOf(item)
            val mark = taskMarkOf(item)
            if (mark?.edge == RunLogTaskEdge.Start) {
                activeTask = mark.name
            }
            val effectiveTask = mark?.name ?: taskOverrideOf(item) ?: activeTask
            val channel = inferLogChannel(kind, text, detail, mark)
            val obj = buildJsonObject {
                put("ts_ms", atMillisOf(item))
                put("level", kind.exportLevelTag())
                put("channel", channel.name)
                if (effectiveTask != null) {
                    put("task", scrubber(effectiveTask))
                } else {
                    put("task", JsonNull)
                }
                put("message", scrubber(stripAnsiEscapes(text)))
                if (!detail.isNullOrBlank()) {
                    put("details_json", scrubber(stripAnsiEscapes(detail)))
                }
            }
            if (index > 0) append('\n')
            append(COMPACT_JSON.encodeToString(JsonObject.serializer(), obj))
            if (mark != null && mark.edge != RunLogTaskEdge.Start) {
                activeTask = null
            }
        }
    }
}

/** 供诊断页在查看历史报告（纯文本 recentLogs / stderrTail / agentDiagTail）时导出合法脱敏 JSONL */
fun formatDiagnosticTailRedactedJsonl(
    recentLogs: List<String>,
    stderrTail: List<String>,
    agentDiagTail: List<String> = emptyList(),
    scrubber: (String) -> String = ::redactLogText,
): String {
    if (recentLogs.isEmpty() && stderrTail.isEmpty() && agentDiagTail.isEmpty()) return ""
    val lines = ArrayList<String>(recentLogs.size + stderrTail.size + agentDiagTail.size)
    for (raw in recentLogs) {
        val parsedLevel = inferPlainLineSeverity(raw)
        val kind = inferDiagnosticTailKind(raw, DiagnosticTailStream.RECENT)
        val channel = inferLogChannel(kind, raw)
        val obj = buildJsonObject {
            put("stream", "log")
            put("level", parsedLevel.name)
            put("channel", channel.name)
            put("message", scrubber(stripAnsiEscapes(raw)))
        }
        lines.add(COMPACT_JSON.encodeToString(JsonObject.serializer(), obj))
    }
    for (raw in stderrTail) {
        val channel = inferLogChannel(RunLogKind.AgentError, raw)
        val obj = buildJsonObject {
            put("stream", "stderr")
            put("level", AppLogLevelFilter.ERROR.name)
            put("channel", channel.name)
            put("message", scrubber(stripAnsiEscapes(raw)))
        }
        lines.add(COMPACT_JSON.encodeToString(JsonObject.serializer(), obj))
    }
    for (raw in agentDiagTail) {
        val parsedLevel = inferPlainLineSeverity(raw)
        val kind = inferDiagnosticTailKind(raw, DiagnosticTailStream.AGENT_DIAG)
        val channel = inferLogChannel(kind, raw)
        val obj = buildJsonObject {
            put("stream", "agent_diag")
            put("level", parsedLevel.name)
            put("channel", channel.name)
            put("message", scrubber(stripAnsiEscapes(raw)))
        }
        lines.add(COMPACT_JSON.encodeToString(JsonObject.serializer(), obj))
    }
    return lines.joinToString("\n")
}

/** 诊断页纯文本 tail 行级别粗判：剥离 ANSI 后兼容标准日志头、`[stderr]` 与 `@@PETIT:*@@` 诊断前缀 */
fun inferPlainLineSeverity(line: String): AppLogLevelFilter {
    val clean = stripAnsiEscapes(line)
    parseAppLogLineLevel(clean)?.let { return it }
    val upper = clean.uppercase(Locale.US)
    val trimmedUpper = upper.trimStart()
    return when {
        // 显式协议前缀优先于正文关键词子串，避免 WARN/DEBUG 正文含 "error" 字样被误判为 ERROR
        trimmedUpper.startsWith("[STDERR]") ||
            trimmedUpper.startsWith("@@PETIT:ERR@@") ||
            trimmedUpper.startsWith("@@PETIT:ERROR@@") -> AppLogLevelFilter.ERROR
        trimmedUpper.startsWith("@@PETIT:WARN@@") -> AppLogLevelFilter.WARN
        trimmedUpper.startsWith("@@PETIT:DEBUG@@") -> AppLogLevelFilter.DEBUG
        "[ERR" in upper ||
            "ERROR" in upper ||
            "FATAL" in upper ||
            "TRACEBACK" in upper ||
            "EXCEPTION" in upper -> AppLogLevelFilter.ERROR
        "[WARN" in upper || "WARN" in upper -> AppLogLevelFilter.WARN
        "[DBG]" in upper -> AppLogLevelFilter.DEBUG
        else -> AppLogLevelFilter.INFO
    }
}

fun formatRawLinesRedactedText(
    lines: List<String>,
    scrubber: (String) -> String = ::redactLogText,
): String = lines.joinToString("\n") { scrubber(stripAnsiEscapes(it)) }

private fun RunLogKind.exportLevelTag(): String = when (this) {
    RunLogKind.Debug -> "DEBUG"
    RunLogKind.Info -> "INFO"
    RunLogKind.Success -> "SUCCESS"
    RunLogKind.Warning -> "WARN"
    RunLogKind.Error -> "ERROR"
    RunLogKind.Agent -> "AGENT"
    RunLogKind.AgentError -> "AGENT_ERR"
    RunLogKind.Focus -> "FOCUS"
    RunLogKind.Verbose -> "VERBOSE"
}
