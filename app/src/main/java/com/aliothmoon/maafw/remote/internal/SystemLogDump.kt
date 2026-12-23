package com.aliothmoon.maafw.remote.internal

import com.aliothmoon.maafw.third.Ln
import java.util.Locale
import java.util.concurrent.TimeUnit

/**
 * 替被杀的上一个特权进程翻系统日志：lmkd、AMS、厂商守护进程杀进程只写 logcat
 *
 * 只留提到死者的行，同时段别的查杀只计条数，不把别的应用带出设备
 */
internal object SystemLogDump {

    private const val TAG = "SystemLogDump"
    private const val WAIT_SECONDS = 10L

    fun dump(sinceMs: Long, untilMs: Long, pid: Int, processPrefix: String): String {
        val process = runCatching {
            ProcessBuilder(buildLogcatCommand(sinceMs))
                .redirectErrorStream(true)
                .start()
        }.getOrElse {
            Ln.w("$TAG: start logcat failed", it)
            return "# logcat start failed: ${it.message}"
        }
        return try {
            val result = process.inputStream.bufferedReader().useLines { lines ->
                SystemLogFilter.filter(lines, pid, processPrefix, untilMs)
            }
            if (!process.waitFor(WAIT_SECONDS, TimeUnit.SECONDS)) process.destroy()
            result.render(sinceMs, untilMs)
        } catch (e: Exception) {
            Ln.w("$TAG: read logcat failed", e)
            process.destroy()
            "# logcat read failed: ${e.message}"
        }
    }

    internal fun buildLogcatCommand(sinceMs: Long): List<String> {
        val since = String.format(Locale.US, "%d.%03d", sinceMs / 1000, sinceMs % 1000)
        // 显式带上 -b crash，确保 native 崩溃的 F DEBUG tombstone 与 backtrace 不被部分机型 default 缓冲漏采
        return listOf("logcat", "-d", "-b", "default", "-b", "events", "-b", "crash", "-v", "epoch", "-t", since)
    }
}

internal object SystemLogFilter {

    private const val MAX_LINES = 300
    private const val MAX_DEBUG_WINDOW_LINES = 80
    private val KILL = Regex("kill", RegexOption.IGNORE_CASE)
    // `-v epoch` 行格式：<epoch.ms> <dumperPid> <tid> <level> <tag>: <message>
    private val DEBUG_LINE = Regex("""^\s*\d+(?:\.\d+)?\s+(\d+)\s+\d+\s+[VDIWEFAS]\s+DEBUG\s*:""")
    private val CRASH_DUMP_LINE = Regex("""^\s*\d+(?:\.\d+)?\s+(\d+)\s+\d+\s+[VDIWEFAS]\s+crash_dump(?:32|64)?\s*:""")
    private val TOMBSTONE_BOUNDARY = Regex("""\*\*\* \*\*\* \*\*\*""")
    private val TOMBSTONE_PID_HEADER = Regex("""\bpid:\s*(\d+)\b""")

    class Result(val kept: List<String>, val otherKills: Int, val scanned: Int) {
        fun render(sinceMs: Long, untilMs: Long): String = buildString {
            append("# window ").append(sinceMs).append("..").append(untilMs)
            append(", scanned ").append(scanned)
            append(", kept ").append(kept.size)
            append(", other kill lines ").append(otherKills).append('\n')
            kept.forEach { append(it).append('\n') }
        }
    }

    /** [lines] 须按时间排好，越过 [untilMs] 即停 */
    fun filter(
        lines: Sequence<String>,
        pid: Int,
        processPrefix: String,
        untilMs: Long,
        maxLines: Int = MAX_LINES,
        maxDebugWindowLines: Int = MAX_DEBUG_WINDOW_LINES,
    ): Result {
        // 整数匹配：1234 不命中 12345
        val pidToken = Regex("""\b$pid\b""")
        val kept = ArrayDeque<String>()
        var otherKills = 0
        var scanned = 0
        // F DEBUG 后续的 signal / Abort message / 寄存器 / backtrace 行不再重复目标 pid，
        // 仅允许 Cmdline/进程前缀或精确 pid: <pid> 头（以及匹配目标的 crash_dump 行）开启有界续采窗口；
        // 多缓冲按时间合并时穿插的非 DEBUG 行或异 dumper 行不关闭窗口，仅在 *** *** *** 边界、同 dumper 异进程 pid 头或窗口耗尽时关闭。
        var debugWindowRemaining = 0
        var debugDumperPid: String? = null

        fun keep(line: String) {
            kept.addLast(line)
            // 离死亡越近越要紧，超了丢最早的
            if (kept.size > maxLines) kept.removeFirst()
        }

        for (line in lines) {
            val at = epochMs(line)
            if (at != null && at > untilMs) break
            scanned++

            val matchesPrefix = processPrefix.isNotEmpty() && processPrefix in line
            val debugMatch = DEBUG_LINE.find(line)
            val isDebugLine = debugMatch != null

            if (isDebugLine) {
                val lineDumperPid = debugMatch.groupValues[1]
                val sameDumper = debugDumperPid == null || lineDumperPid == debugDumperPid
                val isTombstoneBoundary = TOMBSTONE_BOUNDARY.containsMatchIn(line)
                val tombstonePid = TOMBSTONE_PID_HEADER.find(line)?.groupValues?.get(1)?.toIntOrNull()
                val isForeignTombstonePid = tombstonePid != null && tombstonePid != pid

                if (isForeignTombstonePid) {
                    // 明确标注异进程 pid 的 tombstone 头：拒收（防复用 tid 碰撞）；仅同 dumper 时关闭当前续采窗口。
                    if (debugWindowRemaining > 0 && sameDumper) {
                        debugWindowRemaining = 0
                        debugDumperPid = null
                    }
                    if (KILL.containsMatchIn(line)) otherKills++
                    continue
                }

                if (isTombstoneBoundary) {
                    if (debugWindowRemaining > 0) {
                        debugWindowRemaining = 0
                        debugDumperPid = null
                    }
                    if (KILL.containsMatchIn(line)) otherKills++
                    continue
                }

                // DEBUG 行仅按进程前缀或精确 pid: <pid> 锚定开窗，严禁用裸 \b$pid\b（会与 uid: 10xxx / 寄存器碰撞）。
                if (matchesPrefix || tombstonePid == pid) {
                    keep(line)
                    debugWindowRemaining = maxDebugWindowLines
                    debugDumperPid = lineDumperPid
                    continue
                }

                if (debugWindowRemaining > 0 && sameDumper) {
                    keep(line)
                    debugWindowRemaining--
                    if (debugWindowRemaining == 0) debugDumperPid = null
                    continue
                }

                // 异 dumper 穿插的 DEBUG 行或窗口外 DEBUG 行：跳过且不关闭当前活跃窗口。
                if (KILL.containsMatchIn(line)) otherKills++
                continue
            }

            // 非 DEBUG 行：穿插出现时保留活跃中的 DEBUG tombstone 续采窗口不被误关。
            val matchesTarget = matchesPrefix || pidToken.containsMatchIn(line)
            if (matchesTarget) {
                keep(line)
                val crashDumpMatch = CRASH_DUMP_LINE.find(line)
                if (crashDumpMatch != null) {
                    debugWindowRemaining = maxDebugWindowLines
                    debugDumperPid = crashDumpMatch.groupValues[1]
                }
                continue
            }

            if (KILL.containsMatchIn(line)) {
                otherKills++
            }
        }
        return Result(kept.toList(), otherKills, scanned)
    }

    /** `-v epoch` 行首是「秒.毫秒」，分隔线等解析不了的返回 null */
    internal fun epochMs(line: String): Long? {
        val token = line.trimStart().substringBefore(' ')
        val seconds = token.substringBefore('.').toLongOrNull() ?: return null
        val millis = token.substringAfter('.', "").take(3).padEnd(3, '0').toLongOrNull() ?: 0L
        return seconds * 1000 + millis
    }
}
