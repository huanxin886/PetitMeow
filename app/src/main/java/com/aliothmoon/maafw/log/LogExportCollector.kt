package com.aliothmoon.maafw.log

import java.io.File

/**
 * 挑出要打进 zip 的文件；不删源、不写盘，纯函数好测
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
        "/focus/",
        "/manual/",
        "/logcat/",
        "/crash/",
        "/privileged_death/",
    )

    /**
     * agent 以 PI 根为工作目录，日志写在它下面；外壳不知道这些文件会不会轮转，一律只收近 7 天
     *
     * [include] 是相对 [root] 的 glob，来自配方的 `logs.include`
     */
    data class PiLogs(val root: File, val include: List<String>)

    /** MaaFramework 轮转出的备份，份数不设上限 */
    private val MAAFW_BACKUP = Regex("""maafw\.bak\..+\.log""")

    private val IMAGE_EXTENSIONS = setOf("png", "jpg", "jpeg")

    /**
     * 一次导出怎么装：[required] 全带；[optional] 按体积预算从头装，装不下的丢
     *
     * [optional] 已排好：各目录轮流出最新一份，免得一个目录挤掉别的
     */
    data class Plan(val required: List<File>, val optional: List<File>)

    /** 当前的 `maafw.log` 算必带：失败现场在它的尾巴上，刚轮转完的话在最新那份备份里 */
    fun plan(files: List<File>): Plan {
        val (optional, required) = files.partition { file ->
            isRolling(file.invariantSeparatorsPath) ||
                MAAFW_BACKUP.matches(file.name) ||
                file.extension.lowercase() in IMAGE_EXTENSIONS
        }
        return Plan(required, newestFirstAcrossDirs(optional))
    }

    private fun newestFirstAcrossDirs(files: List<File>): List<File> {
        val modified = files.associateWith { it.lastModified() }
        val newest = compareByDescending<File> { modified.getValue(it) }
            .thenBy { it.extension.lowercase() in IMAGE_EXTENSIONS }
        return files.groupBy { it.parentFile }.values
            .flatMap { it.sortedWith(newest).withIndex() }
            .sortedWith(compareBy<IndexedValue<File>> { it.index }.thenBy(newest) { it.value })
            .map { it.value }
    }

    fun collect(roots: List<File>, now: Long, piLogs: PiLogs? = null): List<File> {
        val rollingCutoff = now - ROLLING_KEEP_DAYS * MS_PER_DAY
        val own = roots.asSequence()
            .filter { it.isDirectory }
            .flatMap { it.walkTopDown() }
            .filter { it.isFile }
            .filter { shouldExport(it, rollingCutoff) }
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
        val minTs = windowStartMs?.let { (it - DEFAULT_EVIDENCE_SLACK_MS).coerceAtLeast(0L) }
        val maxTs = windowEndMs?.let { it + DEFAULT_EVIDENCE_SLACK_MS }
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

    private fun isFrameworkLogFile(file: File): Boolean {
        val name = file.name.lowercase()
        return name == "maafw.log" || name == "maa.log" || MAAFW_BACKUP.matches(file.name)
    }

    private const val DEFAULT_FRAMEWORK_WINDOW_SLACK_MS = 5L * 60L * 1_000L
    private const val DEFAULT_EVIDENCE_SLACK_MS = 2L * 60L * 1_000L
    private const val DEFAULT_EVIDENCE_LIMIT = 8

    private fun shouldExport(file: File, rollingCutoff: Long): Boolean {
        val path = file.invariantSeparatorsPath
        // 上一次导出的 zip 不能再打进这一次，否则每导一次体积翻一倍
        if (path.contains("/$EXPORT_DIR_NAME/")) return false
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
                val relative = file.relativeTo(piLogs.root).invariantSeparatorsPath
                patterns.any { it.matches(relative) }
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
