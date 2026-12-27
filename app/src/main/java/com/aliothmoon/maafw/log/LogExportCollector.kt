package com.aliothmoon.maafw.log

import io.github.huanxin886.petitmeow.core.storage.AppStorageRegistry
import java.io.File

/**
 * 挑出要打进 zip 的文件；严格只读（不删源、不写盘、绝不在 `maafw.log` 目录内创建或删除任何临时子目录，
 * 满足上游 #631 MaaFramework `Logger::start_logging` 遍历安全约束），纯函数好测。
 *
 * 我们的日志分在两棵目录下（`log/` 与 `debug/`），有意不归拢成一棵：`debug/` 那份的路径
 * 在特权进程侧是硬解析的（见 `RemoteBootTrace`），挪了要连着改两边
 */
object LogExportCollector {

    const val EXPORT_DIR_NAME = "export"

    /** `<filesDir>/debug/runs/<run_id>/` 结构化运行诊断报告与 UID 涂黑截图目录 */
    const val RUN_DIAGNOSTICS_DIR_NAME = "runs"

    /**
     * 会无限长的那几个目录只留近 7 天；其余（app.log、maa.log、触发日志）本身就有上限，全带
     *
     * 份数没上限的还要过体积预算，见 [plan]
     */
    const val ROLLING_KEEP_DAYS = 7

    private const val MS_PER_DAY = 24L * 60 * 60 * 1000

    /**
     * 按次或按轮堆文件的目录
     *
     * 加新目录时记得往这里补一条，否则一年后的导出包会有上千个文件
     */
    private val ROLLING_MARKERS = listOf(
        "/run/",
        "/debug/runs/",
        "/debug/inspect/",
        "/focus/",
        "/manual/",
        "/logcat/",
        "/crash/",
        "/privileged_death/",
        "/on_error/",
    )

    /**
     * agent 以 PI 根为工作目录，日志写在它下面；外壳不知道这些文件会不会轮转，一律只收近 7 天
     *
     * [include] 是相对 [root] 的 glob，来自配方的 `logs.include`
     */
    data class PiLogs(val root: File, val include: List<String>)

    /** MaaFramework 轮转出的备份，份数不设上限；v6 起轮转完压成 `.log.gz` */
    private val MAAFW_BACKUP = Regex("""maafw\.bak\..+\.log(?:\.gz)?""")

    /** v6 轮转、压缩写到一半的临时文件：不参与导出，避免夹带损坏半成品或上百 MB 孤儿 */
    private val MAAFW_TEMP = Regex("""maafw\.bak\..+\.tmp""")

    private const val MAAFW_LOG = "maafw.log"

    private val IMAGE_EXTENSIONS = setOf("png", "jpg", "jpeg", "bmp", "webp")

    /**
     * 一次导出怎么装：[required] 全带；[texts]、[shellBackups]、[errorShots] 依次各先占剩余预算的一半；
     * [optional] 是必带之外的全部，前面没装下的在这里还有机会
     */
    data class Plan(
        val required: List<File>,
        val texts: List<File>,
        val shellBackups: List<File>,
        val errorShots: List<File>,
        val optional: List<File>,
    )

    /**
     * [piRoot] 下的日志外壳不知道会不会轮转，不能必带：一份不轮转的 agent 日志就能把别的全挤出包
     *
     * agent 的轮转备份九成是与外壳日志重复的事件行，一份却要占几 MB，排在最后
     */
    fun plan(files: List<File>, piRoot: File? = null): Plan {
        fun fromAgent(file: File) = piRoot != null && file.startsWith(piRoot)

        val (images, logs) = files.partition { it.extension.lowercase() in IMAGE_EXTENSIONS }
        val (backups, current) = logs.partition { MAAFW_BACKUP.matches(it.name) }
        val (agentBackups, shellBackups) = backups.partition(::fromAgent)
        val (texts, required) = current.partition { isRolling(it.invariantSeparatorsPath) || fromAgent(it) }

        val modified = files.associateWith { it.lastModified() }
        val newest = compareByDescending<File> { modified.getValue(it) }
            .thenBy { it.extension.lowercase() in IMAGE_EXTENSIONS }
        return Plan(
            required = required,
            texts = newestFirstAcrossDirs(texts, newest),
            shellBackups = shellBackups.sortedWith(newest),
            errorShots = images.filter(::isErrorShot).sortedWith(newest),
            optional = newestFirstAcrossDirs(texts + shellBackups + images, newest) + agentBackups.sortedWith(newest),
        )
    }

    private fun isErrorShot(file: File): Boolean =
        "/on_error/" in file.invariantSeparatorsPath

    private fun newestFirstAcrossDirs(files: List<File>): List<File> {
        val modified = files.associateWith { it.lastModified() }
        val newest = compareByDescending<File> { modified.getValue(it) }
            .thenBy { it.extension.lowercase() in IMAGE_EXTENSIONS }
        return newestFirstAcrossDirs(files, newest)
    }

    private fun newestFirstAcrossDirs(files: List<File>, newest: Comparator<File>): List<File> {
        return files.groupBy { it.parentFile }.values
            .flatMap { it.sortedWith(newest).withIndex() }
            .sortedWith(compareBy<IndexedValue<File>> { it.index }.thenBy(newest) { it.value })
            .map { it.value }
    }

    fun collect(roots: List<File>, now: Long, piLogs: PiLogs? = null): List<File> {
        val rollingCutoff = now - ROLLING_KEEP_DAYS * MS_PER_DAY
        val own = roots.asSequence()
            .filter { it.isDirectory }
            .flatMap { root ->
                root.walkTopDown()
                    .onFail { _, _ -> }
                    .filter { it.isFile }
                    .filter { file ->
                        // 跳过 root 内部运行期隐藏暂存/原子结果目录（如 .run-results / .rotate_staging），
                        // 按相对路径判定，避免父级临时目录含点号时误伤正常日志（#631）
                        val rel = file.relativeTo(root).invariantSeparatorsPath
                        rel.split('/').none { it.startsWith(".") } && shouldExport(file, rollingCutoff)
                    }
            }
        val agents = piLogs?.let(::piLogFiles).orEmpty().filter { it.lastModified() >= rollingCutoff }
        return (own + agents).toList()
    }

    /**
     * 按会话时间窗筛选框架主日志与轮转备份（`maafw.log`、`maa.log`、`maafw.bak.*.log`），
     * 避免单看最新日志而漏掉启动或前一轮失败现场（例如 163851 中的 `maafw.bak.*`）。
     */
    fun collectTimeWindowedFrameworkLogs(
        roots: List<File>,
        piLogs: PiLogs? = null,
        windowStartMs: Long? = null,
        windowEndMs: Long? = null,
        slackMs: Long = DEFAULT_FRAMEWORK_WINDOW_SLACK_MS,
    ): List<File> {
        val minTs = windowStartMs?.let { (it - slackMs).coerceAtLeast(0L) }
        val maxTs = windowEndMs?.let { it + slackMs }
        val seen = HashSet<String>()
        val candidates = buildList {
            roots.asSequence()
                .filter { it.isDirectory }
                .flatMap { it.walkTopDown() }
                .filter { it.isFile && isFrameworkLogFile(it) }
                .filter { !it.invariantSeparatorsPath.contains("/$EXPORT_DIR_NAME/") }
                .forEach { file ->
                    val key = runCatching { file.canonicalPath }.getOrElse { file.absolutePath }
                    if (seen.add(key)) add(file)
                }
            piLogs?.let(::piLogFiles).orEmpty()
                .filter { isFrameworkLogFile(it) }
                .forEach { file ->
                    val key = runCatching { file.canonicalPath }.getOrElse { file.absolutePath }
                    if (seen.add(key)) add(file)
                }
        }
        return candidates
            .filter { file ->
                val mtime = file.lastModified()
                val afterStart = minTs == null || mtime >= minTs || file.name.equals("maafw.log", ignoreCase = true)
                val beforeEnd = maxTs == null || mtime <= maxTs || file.name.equals("maafw.log", ignoreCase = true)
                afterStart && beforeEnd
            }
            .sortedByDescending { it.lastModified() }
    }

    /** 收集候选证据截图（`debug/runs/<runId>/` 优先，其次时间窗内的 `on_error/`）；调用方必须逐张脱敏后才可打包。 */
    fun collectEvidenceScreenshots(
        roots: List<File>,
        runId: String? = null,
        windowStartMs: Long? = null,
        windowEndMs: Long? = null,
        limit: Int = DEFAULT_EVIDENCE_LIMIT,
    ): List<File> {
        val scopedRun = !runId.isNullOrBlank()
        // 当明确按单次运行（current_run）导出时，收紧 on_error/ 向前容差至 2s，避免混入上一轮运行遗留的旧失败图。
        val preSlackMs = if (scopedRun) CURRENT_RUN_EVIDENCE_PRE_SLACK_MS else DEFAULT_EVIDENCE_SLACK_MS
        val postSlackMs = if (scopedRun) CURRENT_RUN_EVIDENCE_POST_SLACK_MS else DEFAULT_EVIDENCE_SLACK_MS
        val minTs = windowStartMs?.let { (it - preSlackMs).coerceAtLeast(0L) }
        val maxTs = windowEndMs?.let { it + postSlackMs }
        val seen = HashSet<String>()
        val out = mutableListOf<File>()
        for (root in roots) {
            if (!root.isDirectory) continue
            root.walkTopDown()
                .filter { it.isFile && it.extension.lowercase() in IMAGE_EXTENSIONS }
                .filter { file ->
                    val p = file.invariantSeparatorsPath
                    if (p.contains("/$EXPORT_DIR_NAME/")) return@filter false
                    val isRunMatch = !runId.isNullOrBlank() && p.contains("/$RUN_DIAGNOSTICS_DIR_NAME/$runId/")
                    val isOnError = p.contains("/on_error/")
                    if (!isRunMatch && !isOnError) return@filter false
                    if (isRunMatch) return@filter true
                    val mtime = file.lastModified()
                    (minTs == null || mtime >= minTs) && (maxTs == null || mtime <= maxTs)
                }
                .forEach { file ->
                    val key = runCatching { file.canonicalPath }.getOrElse { file.absolutePath }
                    if (seen.add(key)) out += file
                }
        }
        return out.sortedByDescending { it.lastModified() }.take(limit.coerceAtLeast(1))
    }

    /**
     * 按明确 [runId] 精确匹配 `runs/<runId>/report.json` 摘要报告（排除 export/ 目录）。
     * 严守作用域隔离（Astra 03-07）：`runId` 为空直接返回 null；非空时仅接受精确匹配该轮次的报告，
     * 绝不回退混入其他轮次的 `report.json` 造成跨轮次串包污染。
     */
    fun collectLatestRunReport(roots: List<File>, runId: String?): File? {
        val targetRunId = runId?.trim()?.takeIf { it.isNotEmpty() } ?: return null
        val exact = mutableListOf<File>()
        val seen = HashSet<String>()
        for (root in roots) {
            if (!root.isDirectory) continue
            root.walkTopDown()
                .filter { it.isFile && it.name.equals("report.json", ignoreCase = true) }
                .filter { file ->
                    val p = file.invariantSeparatorsPath
                    !p.contains("/$EXPORT_DIR_NAME/") &&
                        p.contains("/$RUN_DIAGNOSTICS_DIR_NAME/$targetRunId/")
                }
                .forEach { file ->
                    val key = runCatching { file.canonicalPath }.getOrElse { file.absolutePath }
                    if (seen.add(key)) exact += file
                }
        }
        return exact.maxByOrNull { it.lastModified() }
    }

    /**
     * 收集 `<logDir>/privileged_death/` 下按修改时间倒序的最新 `death_*.txt` 特权进程死亡取证文件。
     * 目录不存在或无匹配文件时安静返回空列表，不视为缺失错误。
     */
    fun collectPrivilegedDeathFiles(
        roots: List<File>,
        limit: Int = DEFAULT_PRIVILEGED_DEATH_LIMIT,
    ): List<File> {
        val cap = limit.coerceAtLeast(1)
        val seen = HashSet<String>()
        val matches = mutableListOf<File>()
        for (root in roots) {
            if (!root.isDirectory) continue
            val candidateDirs = buildList {
                if (root.name == AppStorageRegistry.DIR_PRIVILEGED_DEATH) add(root)
                val direct = File(root, AppStorageRegistry.DIR_PRIVILEGED_DEATH)
                if (direct.isDirectory) add(direct)
                val underLog = File(File(root, AppStorageRegistry.DIR_LOG), AppStorageRegistry.DIR_PRIVILEGED_DEATH)
                if (underLog.isDirectory) add(underLog)
            }
            for (dir in candidateDirs) {
                if (!dir.isDirectory) continue
                if (dir.invariantSeparatorsPath.contains("/$EXPORT_DIR_NAME/")) continue
                dir.listFiles { file ->
                    file.isFile &&
                        file.length() > 0L &&
                        file.name.startsWith(PRIVILEGED_DEATH_FILE_PREFIX) &&
                        file.name.endsWith(PRIVILEGED_DEATH_FILE_SUFFIX, ignoreCase = true)
                }.orEmpty().forEach { file ->
                    val key = runCatching { file.canonicalPath }.getOrElse { file.absolutePath }
                    if (seen.add(key)) matches += file
                }
            }
        }
        return matches
            .sortedWith(compareByDescending<File> { it.lastModified() }.thenByDescending { it.name })
            .take(cap)
    }

    /**
     * 将脱敏后的取证文本严格裁剪在 [maxBytes] UTF-8 字节以内，保留首尾关键信号/堆栈行且绝不切断多字节字符。
     */
    fun truncateUtf8HeadAndTail(
        text: String,
        maxBytes: Int = DEFAULT_PRIVILEGED_DEATH_MAX_BYTES,
    ): String {
        if (text.isEmpty()) return text
        val cap = maxBytes.coerceAtLeast(128)
        if (text.toByteArray(Charsets.UTF_8).size <= cap) return text
        val marker = "\n... [truncated] ...\n"
        val markerBytes = marker.toByteArray(Charsets.UTF_8).size
        val contentBudget = (cap - markerBytes).coerceAtLeast(0)
        val headBudget = contentBudget / 2
        val tailBudget = contentBudget - headBudget

        fun utf8CharBytes(codePoint: Int): Int = when {
            codePoint <= 0x7F -> 1
            codePoint <= 0x7FF -> 2
            codePoint <= 0xFFFF -> 3
            else -> 4
        }

        var headEnd = 0
        var headBytes = 0
        var lastHeadNewline = -1
        while (headEnd < text.length) {
            val cp = text.codePointAt(headEnd)
            val charLen = Character.charCount(cp)
            val byteLen = utf8CharBytes(cp)
            if (headBytes + byteLen > headBudget) break
            headBytes += byteLen
            headEnd += charLen
            if (cp == '\n'.code) lastHeadNewline = headEnd
        }
        val cleanHeadEnd = if (lastHeadNewline > 0) lastHeadNewline else headEnd

        var tailStart = text.length
        var tailBytes = 0
        var firstTailLineStart = -1
        while (tailStart > cleanHeadEnd) {
            val cp = text.codePointBefore(tailStart)
            val charLen = Character.charCount(cp)
            val byteLen = utf8CharBytes(cp)
            if (tailBytes + byteLen > tailBudget) break
            tailBytes += byteLen
            tailStart -= charLen
            if (cp == '\n'.code) firstTailLineStart = tailStart + charLen
        }
        val cleanTailStart = if (firstTailLineStart in tailStart..<text.length) firstTailLineStart else tailStart

        val headPart = text.substring(0, cleanHeadEnd).trimEnd('\n')
        val tailPart = text.substring(cleanTailStart).trimStart('\n')
        return "$headPart$marker$tailPart"
    }

    /** 定位最近的 `app.log`（用于脱敏尾部关键事件打包，排除 export/ 目录）。 */
    fun collectAppLogFile(roots: List<File>): File? {
        val candidates = mutableListOf<File>()
        val seen = HashSet<String>()
        for (root in roots) {
            if (!root.isDirectory) continue
            root.walkTopDown()
                .maxDepth(3)
                .filter { it.isFile && it.name.equals("app.log", ignoreCase = true) && it.length() > 0L }
                .filter { !it.invariantSeparatorsPath.contains("/$EXPORT_DIR_NAME/") }
                .forEach { file ->
                    val key = runCatching { file.canonicalPath }.getOrElse { file.absolutePath }
                    if (seen.add(key)) candidates += file
                }
        }
        return candidates.maxByOrNull { it.lastModified() }
    }

    /**
     * 收集 `debug/logcat/` 抓取文件（按子目录 `core/` 与 `app/` 轮流取最新，保留 7 天内文件），
     * 避免 `CurrentRun` / `LatestFailure` 或 `debugMode=true` 导出时丢失虚拟屏建屏档位与系统日志现场。
     */
    fun collectDebugLogcatFiles(
        roots: List<File>,
        nowMs: Long,
        windowStartMs: Long? = null,
        windowEndMs: Long? = null,
        limit: Int = DEFAULT_DEBUG_LOGCAT_LIMIT,
    ): List<File> {
        val rollingCutoff = nowMs - ROLLING_KEEP_DAYS * MS_PER_DAY
        val minTs = windowStartMs?.let { (it - DEFAULT_LOGCAT_WINDOW_SLACK_MS).coerceAtLeast(rollingCutoff) } ?: rollingCutoff
        val maxTs = windowEndMs?.let { it + DEFAULT_LOGCAT_WINDOW_SLACK_MS }
        val seen = HashSet<String>()
        val all = mutableListOf<File>()
        for (root in roots) {
            if (!root.isDirectory) continue
            root.walkTopDown()
                .filter { it.isFile && it.length() > 0L }
                .filter { file ->
                    val p = file.invariantSeparatorsPath
                    !p.contains("/$EXPORT_DIR_NAME/") && p.contains("/logcat/")
                }
                .forEach { file ->
                    val key = runCatching { file.canonicalPath }.getOrElse { file.absolutePath }
                    if (seen.add(key)) all += file
                }
        }
        if (all.isEmpty()) return emptyList()
        val recent = all.filter { it.lastModified() >= rollingCutoff }
        if (recent.isEmpty()) return emptyList()
        // 每个子目录（core/app）始终保留最新一份，防止运行前建屏阶段启动的 logcat 被窗口裁掉
        val newestPerDir = recent.groupBy { it.parentFile }.values
            .mapNotNull { group -> group.maxByOrNull { it.lastModified() } }
            .toSet()
        val windowed = recent.filter { file ->
            if (file in newestPerDir) return@filter true
            val mtime = file.lastModified()
            mtime >= minTs && (maxTs == null || mtime <= maxTs)
        }
        return newestFirstAcrossDirs(windowed).take(limit.coerceAtLeast(1))
    }

    /** 计算 `debug/logcat/` 下的规范 ZIP 条目路径，防路径穿越。 */
    fun debugLogcatEntryPath(file: File): String {
        val path = file.invariantSeparatorsPath
        val marker = "/logcat/"
        val idx = path.lastIndexOf(marker)
        val rawRel = if (idx >= 0) path.substring(idx + marker.length) else file.name
        val safeRel = rawRel.split('/')
            .filter { it.isNotBlank() && it != "." && it != ".." }
            .joinToString("/")
            .ifBlank { file.name }
        return "debug/logcat/$safeRel"
    }

    /**
     * 有界读取 logcat 文件：未超上限时全量读；超上限时保留首部（含 VD created/effective 建屏日志）+ 尾部（含故障现场）。
     * 在打开 [java.io.RandomAccessFile] 后以句柄实测长度为准，避免并发日志轮转截断时触发 `EOFException`（AR-045）。
     */
    fun readBoundedHeadAndTail(
        file: File,
        maxBytes: Int = DEFAULT_DEBUG_LOGCAT_PER_FILE_MAX_BYTES,
        headBytes: Int = DEFAULT_DEBUG_LOGCAT_HEAD_BYTES,
    ): String {
        val cap = maxBytes.coerceAtLeast(1024)
        return java.io.RandomAccessFile(file, "r").use { raf ->
            val length = raf.length()
            if (length <= 0L) return@use ""
            if (length <= cap.toLong()) {
                val all = ByteArray(length.toInt())
                val n = raf.read(all)
                return@use if (n <= 0) "" else String(all, 0, n, Charsets.UTF_8)
            }
            val safeHead = headBytes.coerceIn(512, cap / 2).coerceAtMost(length.toInt())
            val safeTail = (cap - safeHead).coerceAtLeast(512).coerceAtMost(length.toInt())
            val headBuf = ByteArray(safeHead)
            val tailBuf = ByteArray(safeTail)
            raf.seek(0L)
            val headRead = raf.read(headBuf).coerceAtLeast(0)
            val tailStart = (length - safeTail).coerceAtLeast(0L)
            raf.seek(tailStart)
            val tailRead = raf.read(tailBuf).coerceAtLeast(0)
            val headLines = String(headBuf, 0, headRead, Charsets.UTF_8).lines().let {
                if (it.size > 1) it.dropLast(1) else it
            }
            val tailLines = String(tailBuf, 0, tailRead, Charsets.UTF_8).lines().let {
                if (it.size > 1) it.drop(1) else it
            }
            val omitted = (length - headRead - tailRead).coerceAtLeast(0L)
            buildString {
                append(headLines.joinToString("\n"))
                append("\n... [truncated ").append(omitted).append(" bytes] ...\n")
                append(tailLines.joinToString("\n"))
            }
        }
    }

    /** 未压缩日志有界尾部读取结果（在同一文件句柄内原子判定是否发生截断，避免 TOCTOU）。 */
    data class BoundedTailText(
        val text: String,
        val truncated: Boolean,
    )

    /**
     * 有界读取日志文件尾部（最多 [maxBytes] 字节与 [maxLines] 行），防止大日志文件撑爆内存或导出包体积。
     * 在打开句柄后以实测长度读取，防止并发截断引发 `EOFException`（AR-045）。
     */
    fun readBoundedTail(
        file: File,
        maxLines: Int = DEFAULT_APP_LOG_TAIL_LINES,
        maxBytes: Int = DEFAULT_APP_LOG_TAIL_MAX_BYTES,
    ): String = readBoundedTailWithMeta(file, maxLines = maxLines, maxBytes = maxBytes).text

    fun readBoundedTailWithMeta(
        file: File,
        maxLines: Int = DEFAULT_APP_LOG_TAIL_LINES,
        maxBytes: Int = DEFAULT_APP_LOG_TAIL_MAX_BYTES,
    ): BoundedTailText {
        val cap = maxBytes.coerceAtLeast(1)
        val lineLimit = maxLines.coerceAtLeast(1)
        return java.io.RandomAccessFile(file, "r").use { raf ->
            val length = raf.length()
            if (length <= 0L) return@use BoundedTailText(text = "", truncated = false)
            val truncatedByBytes = length > cap.toLong()
            val bytesToRead = minOf(length, cap.toLong()).toInt()
            val rawBytes = ByteArray(bytesToRead)
            val startOffset = (length - bytesToRead).coerceAtLeast(0L)
            raf.seek(startOffset)
            var offset = 0
            while (offset < bytesToRead) {
                val read = raf.read(rawBytes, offset, bytesToRead - offset)
                if (read <= 0) break
                offset += read
            }
            if (offset <= 0) return@use BoundedTailText(text = "", truncated = truncatedByBytes)
            val text = String(rawBytes, 0, offset, Charsets.UTF_8)
            // 不限制行数时走零拆行快路径：直接跳过首段半行，避免对 2 MB 日志创建数万~数百万个行 String 对象。
            if (lineLimit == Int.MAX_VALUE) {
                val sliced = if (startOffset > 0L) {
                    val firstNewline = text.indexOf('\n')
                    if (firstNewline in 0 until text.length - 1) text.substring(firstNewline + 1) else text
                } else {
                    text
                }
                return@use BoundedTailText(text = sliced, truncated = truncatedByBytes)
            }
            val lines = text.lines()
            val trimmed = if (startOffset > 0L && lines.size > 1) {
                // 从中间截断的首行可能不完整（含半个多字节字符），丢弃首片避免乱码
                lines.drop(1)
            } else {
                lines
            }
            val truncatedByLines = trimmed.size > lineLimit
            BoundedTailText(
                text = trimmed.takeLast(lineLimit).joinToString("\n"),
                truncated = truncatedByBytes || truncatedByLines,
            )
        }
    }

    private fun isFrameworkLogFile(file: File): Boolean {
        if (MAAFW_TEMP.matches(file.name)) return false
        val name = file.name.lowercase()
        return name == "maafw.log" || name == "maa.log" || MAAFW_BACKUP.matches(file.name)
    }

    private const val DEFAULT_FRAMEWORK_WINDOW_SLACK_MS = 5L * 60L * 1_000L
    private const val DEFAULT_LOGCAT_WINDOW_SLACK_MS = 10L * 60L * 1_000L
    private const val DEFAULT_EVIDENCE_SLACK_MS = 2L * 60L * 1_000L
    private const val CURRENT_RUN_EVIDENCE_PRE_SLACK_MS = 2_000L
    private const val CURRENT_RUN_EVIDENCE_POST_SLACK_MS = 15_000L
    private const val DEFAULT_EVIDENCE_LIMIT = 8
    const val DEFAULT_PRIVILEGED_DEATH_LIMIT = 3
    const val DEFAULT_PRIVILEGED_DEATH_MAX_BYTES = 64 * 1024
    private const val PRIVILEGED_DEATH_FILE_PREFIX = "death_"
    private const val PRIVILEGED_DEATH_FILE_SUFFIX = ".txt"
    const val DEFAULT_DEBUG_LOGCAT_LIMIT = 6
    const val DEFAULT_DEBUG_LOGCAT_PER_FILE_MAX_BYTES = 512 * 1024
    const val DEFAULT_DEBUG_LOGCAT_HEAD_BYTES = 64 * 1024
    const val DEFAULT_APP_LOG_TAIL_LINES = 400
    const val DEFAULT_APP_LOG_TAIL_MAX_BYTES = 128 * 1024

    private fun shouldExport(file: File, rollingCutoff: Long): Boolean {
        val path = file.invariantSeparatorsPath
        // 上一次导出的 zip 不能再打进这一次，否则每导一次体积翻一倍
        if (path.contains("/$EXPORT_DIR_NAME/")) return false
        if (MAAFW_TEMP.matches(file.name)) return false
        if (!isRolling(path)) return true
        return file.lastModified() >= rollingCutoff
    }

    private fun isRolling(path: String): Boolean = ROLLING_MARKERS.any { path.contains(it) }

    /** 从各 glob 里不含通配符的那段目录开始走：PI 根下的资源文件成千上万 */
    fun piLogFiles(piLogs: PiLogs): Sequence<File> {
        if (piLogs.include.isEmpty() || !piLogs.root.isDirectory) return emptySequence()
        val patterns = piLogs.include.map(::globToRegex)
        val prefixes = piLogs.include.map(::staticPrefix).distinct()
        // 套在别的前缀里面的不再单走，免得同一棵子树走两遍
        val starts = prefixes.filterNot { p -> prefixes.any { q -> q != p && (q.isEmpty() || p.startsWith("$q/")) } }
        return starts.asSequence()
            .map { File(piLogs.root, it) }
            .filter { it.isDirectory }
            .flatMap { it.walkTopDown() }
            .filter { file ->
                if (MAAFW_TEMP.matches(file.name)) return@filter false
                val relative = file.relativeTo(piLogs.root).invariantSeparatorsPath
                // v6 把轮转备份就地压成 `.gz`，按原名写的 glob 也要认
                val uncompressed = relative.removeSuffix(".gz")
                patterns.any { it.matches(relative) || it.matches(uncompressed) }
            }
            .filter { it.isFile }
    }

    internal fun staticPrefix(glob: String): String =
        glob.split('/').dropLast(1).takeWhile { '*' !in it && '?' !in it }.joinToString("/")

    /** 与配方 `include` 同一套写法：`**` 跨目录，`*`、`?` 不跨 `/` */
    internal fun globToRegex(glob: String): Regex {
        val out = StringBuilder()
        var i = 0
        while (i < glob.length) {
            when {
                glob.startsWith("**/", i) -> {
                    out.append("(?:.*/)?")
                    i += 3
                }
                glob.startsWith("**", i) -> {
                    out.append(".*")
                    i += 2
                }
                else -> {
                    out.append(
                        when (val c = glob[i]) {
                            '*' -> "[^/]*"
                            '?' -> "[^/]"
                            else -> Regex.escape(c.toString())
                        },
                    )
                    i++
                }
            }
        }
        return Regex(out.toString())
    }
}
