package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.domain.SECRET_MASK
import com.aliothmoon.maafw.runner.PETIT_METRIC_PREFIX
import io.github.huanxin886.petitmeow.core.logging.RedactionProfile
import io.github.huanxin886.petitmeow.core.logging.UnifiedRedactor
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger

/**
 * 筛选值得落入失败诊断包 `agent_diag_tail.log` / `report.json` 的 `petit_agent` 诊断行。
 *
 * 目的：
 * - 捕获 C++ `AgentRuntime::log_diag`（`[petit-agent] ...` 走 stdout）、`ort=`、
 *   `ModelRegistry`、`NNAPI`、`AI模型回退`、`model_ep_*`、`model_inference_summary`、
 *   `@@PETIT:CONFIG_ACK@@`、`@@PETIT:WARN@@`/`@@PETIT:ERR@@` 及全部 stderr 尾行；
 * - 明确剔除高频逐帧遥测行（普通 fps/phase/round_metrics），避免 200 行窗口被刷屏挤空。
 */
internal object AgentDiagTailFilter {
    private val ANSI_ESCAPE_RE = Regex("\u001B\\[[0-9;?]*[a-zA-Z]")

    private val HIGH_SIGNAL_TOKENS = listOf(
        "ort=",
        "ModelRegistry",
        "AI模型回退",
        "InferenceExecutionProvider",
        "model_ep_status",
        "model_ep_fallback",
        "model_ep_circuit_open",
        "model_inference_summary",
        "MODEL_EP_FALLBACK",
        "MODEL_EP_CIRCUIT_OPEN",
        "MODEL_LOAD_FAILED",
        "MODEL_FILE_MISSING",
        "CoastalAiBundle",
    )

    private val STARTUP_HEADER_TOKENS = listOf(
        "启动参数",
        "ModelRegistry 懒加载已就绪",
        "已应用 InferenceExecutionProvider",
        "ort=",
        "CoastalAiBundle:",
    )

    fun stripAnsi(raw: String): String =
        if ('\u001B' in raw) ANSI_ESCAPE_RE.replace(raw, "") else raw

    fun isStartupHeaderLine(cleanLine: String): Boolean {
        if (cleanLine.isBlank()) return false
        if (cleanLine.startsWith(PETIT_METRIC_PREFIX)) return false
        return STARTUP_HEADER_TOKENS.any { cleanLine.contains(it, ignoreCase = false) }
    }

    /** 是否属于需收录进 `agent_diag_tail` 的高价值诊断行（已剥离 ANSI 并 trim）。 */
    fun isDiagnosticLine(cleanLine: String, fromStderr: Boolean): Boolean {
        if (cleanLine.isBlank()) return false
        if (fromStderr) return true
        if (containsHighSignalToken(cleanLine)) return true
        if (cleanLine.startsWith("[petit-agent]")) return true
        if (cleanLine.startsWith(PiPipelineDeepMerger.PETIT_CONFIG_ACK_PREFIX)) return true
        if (cleanLine.startsWith("@@PETIT:WARN@@") || cleanLine.startsWith("@@PETIT:ERR@@") ||
            cleanLine.startsWith("@@PETIT:ERROR@@")
        ) {
            return true
        }
        // 避免逐帧高频 @@PETIT:METRIC@@ 冲掉启动/模型诊断日志（含模型/EP 关键词的 metric 已在上方放行）
        if (cleanLine.startsWith(PETIT_METRIC_PREFIX)) return false
        return false
    }

    /** 是否应同时补录进 `recent_logs`（仅非协议行的 ORT/模型初始化与回退关键信息，供 UI 排查面板直显；排除逐竿 `[AUDIO_CAST]` 统计防止挤空 80 行关键错误窗口）。 */
    fun isRecentLogWorthyDiagLine(cleanLine: String): Boolean {
        if (cleanLine.isBlank()) return false
        if (cleanLine.startsWith("@@PETIT:")) return false
        if (cleanLine.contains("[AUDIO_CAST]")) return false
        return containsHighSignalToken(cleanLine) || cleanLine.startsWith("[petit-agent]")
    }

    fun formatStoredLine(cleanLine: String, fromStderr: Boolean, maxChars: Int = AgentDiagTailBuffer.MAX_LINE_CHARS): String {
        val prefixed = if (fromStderr && !cleanLine.startsWith("[stderr]")) {
            "[stderr] $cleanLine"
        } else {
            cleanLine
        }
        return prefixed.take(maxChars)
    }

    private fun containsHighSignalToken(cleanLine: String): Boolean {
        if (HIGH_SIGNAL_TOKENS.any { cleanLine.contains(it) }) return true
        if (cleanLine.contains("nnapi", ignoreCase = true)) return true
        return false
    }
}

/**
 * 有界线程安全 `petit_agent` 诊断尾日志环形缓冲。
 *
 * 同时保留进程级常驻 Agent 启动头（最多 16 行，覆盖多轮复用场景下不重复打印的 `ort=` / `ModelRegistry`）
 * 与按 `executionId` 隔离的最近 200 行诊断尾缓冲，导出时强制经 [UnifiedRedactor] 脱敏并限流在 `<= 64 KiB`。
 */
class AgentDiagTailBuffer(
    private val maxLinesPerRun: Int = MAX_DIAG_LINES,
    private val maxRetainedRuns: Int = MAX_RETAINED_RUNS,
    private val maxStartupHeaders: Int = MAX_STARTUP_HEADER_LINES,
) {
    private val lock = Any()
    private val startupHeaders = ArrayDeque<String>()
    private val runs = LinkedHashMap<String, ArrayDeque<String>>()
    private var latestRunId: String? = null

    fun record(executionId: String?, rawChunk: String, fromStderr: Boolean) {
        if (rawChunk.isBlank()) return
        val normalizedRunId = executionId?.trim()?.takeIf(String::isNotEmpty)
        rawChunk.lineSequence().forEach { rawLine ->
            val clean = AgentDiagTailFilter.stripAnsi(rawLine).trim()
            if (clean.isEmpty()) return@forEach
            val isHeader = !fromStderr && AgentDiagTailFilter.isStartupHeaderLine(clean)
            val isDiag = isHeader || AgentDiagTailFilter.isDiagnosticLine(clean, fromStderr)
            if (!isDiag) return@forEach
            val stored = AgentDiagTailFilter.formatStoredLine(clean, fromStderr)
            synchronized(lock) {
                if (isHeader) {
                    appendStartupHeaderLocked(stored)
                }
                if (normalizedRunId != null) {
                    val queue = runs.getOrPut(normalizedRunId) { ArrayDeque() }
                    appendBoundedLocked(queue, stored, maxLinesPerRun)
                    latestRunId = normalizedRunId
                    pruneOldRunsLocked()
                }
            }
        }
    }

    /** 返回最近常驻 Agent 的启动头行（`ort=` / `ModelRegistry 懒加载已就绪` 等），供报告与导出补全复用场景。 */
    fun snapshotStartupHeaders(): List<String> = synchronized(lock) { startupHeaders.toList() }

    /**
     * 按 [executionId] 返回合并后的诊断尾行（启动头 + 该轮尾行，严守作用域隔离不跨轮串读）；
     * [executionId] 为空时返回空列表，避免无任务授权导出夹带旧运行日志。
     */
    fun snapshotLines(executionId: String?): List<String> {
        val targetId = executionId?.trim()?.takeIf(String::isNotEmpty) ?: return emptyList()
        return synchronized(lock) {
            val runLines = runs[targetId]?.toList().orEmpty()
            mergeStartupAndRunLines(startupHeaders.toList(), runLines, maxLinesPerRun)
        }
    }

    fun clear() = synchronized(lock) {
        startupHeaders.clear()
        runs.clear()
        latestRunId = null
    }

    private fun appendStartupHeaderLocked(line: String) {
        // 新一轮 Agent 冷启动重新打印「启动参数」时刷新启动头，避免堆积多代陈旧版本头
        if (line.contains("启动参数")) {
            startupHeaders.clear()
        }
        if (startupHeaders.lastOrNull() == line) return
        startupHeaders.addLast(line)
        while (startupHeaders.size > maxStartupHeaders) {
            startupHeaders.removeFirst()
        }
    }

    private fun appendBoundedLocked(queue: ArrayDeque<String>, line: String, limit: Int) {
        if (queue.lastOrNull() == line) return
        queue.addLast(line)
        while (queue.size > limit) {
            queue.removeFirst()
        }
    }

    private fun pruneOldRunsLocked() {
        while (runs.size > maxRetainedRuns) {
            val oldest = runs.keys.firstOrNull() ?: break
            if (oldest == latestRunId && runs.size == 1) break
            runs.remove(oldest)
        }
    }

    companion object {
        const val MAX_DIAG_LINES = 200
        const val MAX_DIAG_BYTES = 64 * 1024
        const val MAX_STARTUP_HEADER_LINES = 16
        const val MAX_RETAINED_RUNS = 8
        const val MAX_LINE_CHARS = 512

        /** 合并常驻启动头与本轮尾行：保留不重复的启动头在顶部，避免复用 Agent 时丢失 ORT 初始化上下文。 */
        fun mergeStartupAndRunLines(
            startupHeaders: List<String>,
            runLines: List<String>,
            maxLines: Int = MAX_DIAG_LINES,
        ): List<String> {
            val safeMax = maxLines.coerceAtLeast(1)
            if (runLines.isEmpty() && startupHeaders.isEmpty()) return emptyList()
            val runSet = runLines.toHashSet()
            val missingHeaders = startupHeaders.filter { it.isNotBlank() && it !in runSet }
            if (missingHeaders.isEmpty()) return runLines.takeLast(safeMax)
            val tailBudget = (safeMax - missingHeaders.size).coerceAtLeast(0)
            val keptTail = if (tailBudget > 0) runLines.takeLast(tailBudget) else emptyList()
            return (missingHeaders + keptTail).take(safeMax)
        }

        /**
         * 统一经 [UnifiedRedactor]（`LOCAL_DIAG` 档）与动态密钥脱敏，并硬性限流至
         * `<= maxLines`（默认 200 行）且 UTF-8 字节数 `<= maxBytes`（默认 64 KiB）。
         */
        fun formatBoundedRedactedLog(
            lines: List<String>,
            dynamicSecrets: Collection<String> = emptyList(),
            maxLines: Int = MAX_DIAG_LINES,
            maxBytes: Int = MAX_DIAG_BYTES,
        ): String {
            if (lines.isEmpty()) return ""
            val safeMaxLines = maxLines.coerceAtLeast(1)
            val safeMaxBytes = maxBytes.coerceAtLeast(256)
            val redactedLines = lines
                .asSequence()
                .map { raw ->
                    UnifiedRedactor.redactText(
                        input = AgentDiagTailFilter.stripAnsi(raw).trim(),
                        profile = RedactionProfile.LOCAL_DIAG,
                        dynamicSecrets = dynamicSecrets,
                        dynamicSecretMask = SECRET_MASK,
                    )
                }
                .filter(String::isNotBlank)
                .toList()
                .takeLast(safeMaxLines)

            if (redactedLines.isEmpty()) return ""
            val selectedReversed = ArrayList<String>(redactedLines.size)
            var usedBytes = 0
            for (i in redactedLines.lastIndex downTo 0) {
                val line = redactedLines[i]
                val lineBytes = line.toByteArray(Charsets.UTF_8).size + 1 // 包含结尾 '\n'
                if (usedBytes + lineBytes > safeMaxBytes) {
                    if (selectedReversed.isEmpty()) {
                        selectedReversed += truncateUtf8ToBytes(line, safeMaxBytes - 1)
                    }
                    break
                }
                selectedReversed += line
                usedBytes += lineBytes
            }
            selectedReversed.reverse()
            return selectedReversed.joinToString(separator = "\n", postfix = "\n")
        }

        private fun truncateUtf8ToBytes(text: String, maxBytes: Int): String {
            if (maxBytes <= 0) return ""
            val sb = StringBuilder()
            var used = 0
            for (ch in text) {
                val chBytes = ch.toString().toByteArray(Charsets.UTF_8).size
                if (used + chBytes > maxBytes) break
                sb.append(ch)
                used += chBytes
            }
            return sb.toString()
        }
    }
}

/** 进程级默认 `petit_agent` 诊断尾日志总线，衔接遥测事件流与诊断包导出服务。 */
object AgentDiagTailBus {
    val default = AgentDiagTailBuffer()

    fun record(executionId: String?, rawChunk: String, fromStderr: Boolean) =
        default.record(executionId, rawChunk, fromStderr)

    fun snapshotStartupHeaders(): List<String> = default.snapshotStartupHeaders()

    fun snapshotLines(executionId: String?): List<String> = default.snapshotLines(executionId)

    fun clear() = default.clear()
}
