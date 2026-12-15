package com.aliothmoon.maafw.dataset

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import com.aliothmoon.maafw.capability.UidMasker
import com.aliothmoon.maafw.runner.PetitShot
import com.aliothmoon.maafw.telemetry.RunDiagnosticsStore
import com.aliothmoon.maafw.telemetry.TelemetryScrubber
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FileOutputStream
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.util.Locale
import java.util.UUID
import java.util.zip.Deflater
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.put
import timber.log.Timber

/**
 * 运行期 6 类脱敏截图落盘与单轮 ZIP 压缩打包存储：`files/datasets/pending/<runId>/<event>/<seq>_<tag>.jpg`
 *
 * 硬约束（统一在存储层闭环，调用方不需要各自判重或脱敏）：
 * 1. **先涂黑再落盘**：原始帧只写入私有临时暂存区 `.staging/`，经 `UidMasker` 永久涂黑右下角 UID
 *    并压缩为受控体积 JPEG（`<= 250 KiB`）后才落入 `pending/`；`finally` 必删暂存原图，严禁留存未涂黑帧。
 * 2. **分级限频与单轮上限**：同一 `event+tag` 在 [throttleWindowMs] 内只留 1 帧；单类上限 [maxPerCategoryPerRun]
 *    防止高频鱼影挤占掉头/过桥/卡住名额；单轮总上限 [maxPerRun]（默认 32 张）。
 * 3. **防爆盘 FIFO 配额（Astra U03）**：全局严格 `<= maxTotalBytes`（默认 128 MiB），每次落盘与轮末均执行
 *    FIFO 淘汰（优先回收已上传/已导出目录，仍超限时按修改时间淘汰最旧轮次），杜绝无限积压。
 * 4. **元信息零敏感泄露**：写入 `run_meta.jsonl`、`index.jsonl` 与 ZIP `manifest.json` 前均剥离 UID / Token / IP / 路径。
 */
class DatasetCaptureStore(
    private val rootDir: File,
    private val clock: () -> Long = System::currentTimeMillis,
    private val throttleWindowMs: Long = THROTTLE_WINDOW_MS,
    private val maxPerRun: Int = MAX_PER_RUN,
    private val maxPerCategoryPerRun: Int = MAX_PER_CATEGORY_PER_RUN,
    private val maxTotalBytes: Long = MAX_TOTAL_BYTES,
    private val maxFrameBytes: Int = MAX_FRAME_BYTES,
    /** 读取原始暂存文件 → 右下角 UID 涂黑并压缩输出到目标文件；返回 false 时丢弃该帧 */
    private val maskAndCompress: (rawFile: File, maskedOutFile: File) -> Boolean = { raw, out ->
        defaultMaskAndCompressToJpeg(raw, out, maxFrameBytes)
    },
) {
    private val pendingDir = File(rootDir, PENDING_DIR)
    private val stagingDir = File(rootDir, STAGING_DIR)
    private val indexFile = File(rootDir, INDEX_FILE)
    private val lastCaptureAt = HashMap<String, Long>()
    private val perRunCount = HashMap<String, Int>()
    private val perCategoryCount = HashMap<String, Int>()
    private val seqByRun = HashMap<String, Int>()
    private val lock = Mutex()
    private val indexLock = Any()

    val runDir: File get() = pendingDir

    /** 单轮已保留帧数与上限统计 */
    fun stats(runId: String): CaptureStats {
        val safeRun = safeSegment(runId)
        return CaptureStats(saved = perRunCount[safeRun] ?: 0, limit = maxPerRun)
    }

    fun resetRun(runId: String) {
        val safeRun = safeSegment(runId)
        perRunCount.remove(safeRun)
        seqByRun.remove(safeRun)
        lastCaptureAt.keys.removeAll { it.startsWith("$safeRun|") }
        perCategoryCount.keys.removeAll { it.startsWith("$safeRun|") }
    }

    /**
     * 为一次运行期事件留存 1 张已涂黑右下角 UID 的压缩图。
     * 被节流/配额挡下、截帧失败或涂黑压缩失败时返回 null，且保证不在磁盘残留未涂黑原图。
     */
    suspend fun capture(
        runId: String,
        shot: PetitShot,
        saveCurrentFrame: suspend (String) -> Boolean,
        dynamicSecrets: Collection<String> = emptyList(),
    ): File? {
        val now = clock()
        val safeRun = safeSegment(runId)
        val canonicalEvent = shot.category?.wireName ?: safeSegment(shot.event)
        val safeTag = safeSegment(shot.tag)
        val throttleKey = "$safeRun|$canonicalEvent|$safeTag"
        val categoryKey = "$safeRun|$canonicalEvent"

        val seq = lock.withLock {
            val prev = lastCaptureAt[throttleKey]
            if (prev != null && now - prev < throttleWindowMs) return null
            val saved = perRunCount[safeRun] ?: 0
            if (saved >= maxPerRun) return null
            val catSaved = perCategoryCount[categoryKey] ?: 0
            if (catSaved >= maxPerCategoryPerRun) return null

            lastCaptureAt[throttleKey] = now
            perRunCount[safeRun] = saved + 1
            perCategoryCount[categoryKey] = catSaved + 1
            val next = (seqByRun[safeRun] ?: 0) + 1
            seqByRun[safeRun] = next
            next
        }

        stagingDir.mkdirs()
        val nonce = UUID.randomUUID().toString().take(8)
        // U04: 原始帧与遮罩压缩产物全部先落在私有 .staging/ 隐藏临时文件，完成后再原子移入 pending/，
        // 彻底杜绝并发导出/打包读到未遮罩原图或半成品 JPEG。
        val rawTemp = File(
            stagingDir,
            String.format(Locale.US, ".raw_%s_%04d_%s_%s.png.tmp", safeRun, seq, safeTag, nonce),
        )
        val maskedTemp = File(
            stagingDir,
            String.format(Locale.US, ".masked_%s_%04d_%s_%s.jpg.tmp", safeRun, seq, safeTag, nonce),
        )
        var target: File? = null
        var committed = false
        try {
            if (!saveCurrentFrame(rawTemp.absolutePath) || !rawTemp.isFile || rawTemp.length() <= 0L) {
                return null
            }
            if (!maskAndCompress(rawTemp, maskedTemp) || !maskedTemp.isFile || maskedTemp.length() <= 0L) {
                return null
            }
            val targetDir = File(pendingDir, "$safeRun/$canonicalEvent").apply { mkdirs() }
            val dest = File(targetDir, String.format(Locale.US, "%04d_%s.jpg", seq, safeTag))
            target = dest
            if (!moveAtomically(maskedTemp, dest) || !dest.isFile || dest.length() <= 0L) {
                return null
            }
            committed = true
        } finally {
            // 任何分支都必须立即删除未涂黑暂存原图与残留临时产物
            runCatching { rawTemp.delete() }
            if (!committed) {
                runCatching { maskedTemp.delete() }
                runCatching { target?.delete() }
                lock.withLock {
                    perRunCount[safeRun] = ((perRunCount[safeRun] ?: 1) - 1).coerceAtLeast(0)
                    perCategoryCount[categoryKey] = ((perCategoryCount[categoryKey] ?: 1) - 1).coerceAtLeast(0)
                }
            }
        }

        appendMetadata(safeRun, canonicalEvent, target, shot, now, dynamicSecrets)
        sweepQuota(protectRunId = safeRun)
        return if (target.isFile) target else null
    }

    /** 上传或手动导出成功后打标，供下次启动或配额紧张时优先回收 */
    fun markExported(runId: String) {
        val dir = File(pendingDir, safeSegment(runId))
        if (dir.isDirectory) {
            runCatching { File(dir, EXPORTED_MARKER).createNewFile() }
        }
    }

    /** 上传达到重试上限后打标，防止跨轮无限重试并参与 FIFO 配额优先淘汰 */
    fun markUploadSettled(runId: String) {
        val dir = File(pendingDir, safeSegment(runId))
        if (dir.isDirectory) {
            runCatching { File(dir, UPLOAD_SETTLED_MARKER).createNewFile() }
        }
    }

    fun isUploadSettled(runId: String): Boolean {
        val dir = File(pendingDir, safeSegment(runId))
        return File(dir, EXPORTED_MARKER).exists() || File(dir, UPLOAD_SETTLED_MARKER).exists()
    }

    /** 清理残留暂存文件（防止异常退出遗留未涂黑原图） */
    fun purgeStaging(): Int {
        if (!stagingDir.isDirectory) return 0
        val files = stagingDir.listFiles().orEmpty()
        var removed = 0
        for (f in files) {
            if (f.deleteRecursively()) removed++
        }
        return removed
    }

    /** 新一轮开始前回收已上传或已导出的旧轮次目录 */
    fun cleanupExported(): Int {
        purgeStaging()
        val dirs = pendingDir.listFiles()?.filter { it.isDirectory } ?: return 0
        var removed = 0
        for (dir in dirs) {
            if (!File(dir, EXPORTED_MARKER).exists()) continue
            if (dir.deleteRecursively()) removed++
        }
        if (removed > 0) pruneOrphanIndexEntries()
        return removed
    }

    /**
     * 严格 FIFO 磁盘配额兜底（默认 `<= 128 MiB`）：
     * 1) 先清理 `.staging/` 孤儿原图；
     * 2) 超配额时先按最后修改时间从旧到新删已导出 / 已结算目录；
     * 3) 仍超配额时按 FIFO 删除最旧未导出目录（优先跳过 [protectRunId]）；
     * 4) 若单轮自身超过总配额，按文件名从旧到新裁剪该轮最旧帧直至满足配额。
     */
    fun sweepQuota(protectRunId: String? = null): Long {
        purgeStaging()
        var total = totalBytes()
        if (total <= maxTotalBytes) return total

        val dirs = pendingDir.listFiles()?.filter { it.isDirectory }.orEmpty()
        val safeProtect = protectRunId?.let(::safeSegment)
        // 优先淘汰已导出/已结算目录，再淘汰其他旧目录，最后才动当前活跃轮次
        val ordered = dirs.sortedWith(
            compareBy<File>(
                { it.name == safeProtect },
                { !(File(it, EXPORTED_MARKER).exists() || File(it, UPLOAD_SETTLED_MARKER).exists()) },
                { it.lastModified() },
                { it.name },
            ),
        )
        var removedAny = false
        for (dir in ordered) {
            if (total <= maxTotalBytes) break
            if (dir.name == safeProtect) {
                // 单轮自己超总配额：从最旧帧起裁剪
                val frames = listMaskedImageFiles(dir).sortedBy { it.name }
                for (frame in frames) {
                    if (total <= maxTotalBytes) break
                    val len = frame.length()
                    if (frame.delete()) {
                        total = (total - len).coerceAtLeast(0L)
                        removedAny = true
                    }
                }
                continue
            }
            val size = dirSize(dir)
            if (dir.deleteRecursively()) {
                total = (total - size).coerceAtLeast(0L)
                removedAny = true
                Timber.i("DatasetCapture: FIFO quota reclaimed %s (%d bytes)", dir.name, size)
            }
        }
        if (removedAny || (indexFile.isFile && indexFile.length() > MAX_INDEX_BYTES)) {
            pruneOrphanIndexEntries()
        }
        return totalBytes()
    }

    /** 撤回同意或用户主动清空时调用：立即删除所有暂存原图、待传轮次与索引 */
    fun clearAllPending(): Int {
        purgeStaging()
        val dirs = pendingDir.listFiles()?.filter { it.isDirectory }.orEmpty()
        val removed = dirs.count { it.deleteRecursively() }
        synchronized(indexLock) {
            runCatching { indexFile.delete() }
        }
        perRunCount.clear()
        perCategoryCount.clear()
        seqByRun.clear()
        lastCaptureAt.clear()
        return removed
    }

    fun totalBytes(): Long = dirSize(pendingDir) + if (indexFile.isFile) indexFile.length() else 0L

    /**
     * 轮末把单轮全部已涂黑帧与脱敏 `manifest.json` 打包为单个受控体积 ZIP，供受控遥测通道上传。
     * 无有效帧时返回 null；超出 [maxZipBytes] 时在配额内截断，严禁构造超大包。
     */
    suspend fun packRunToZip(
        runId: String,
        maxZipBytes: Long = MAX_UPLOAD_ZIP_BYTES,
        dynamicSecrets: Collection<String> = emptyList(),
        ioDispatcher: CoroutineDispatcher = Dispatchers.IO,
        maxFrames: Int = MAX_UPLOAD_FRAMES,
    ): RuntimeCaptureZipBundle? = withContext(ioDispatcher) {
        val safeRun = safeSegment(runId)
        val dir = File(pendingDir, safeRun)
        if (!dir.isDirectory) return@withContext null

        val frameFiles = listMaskedImageFiles(dir).sortedBy { it.relativeTo(dir).invariantSeparatorsPath }
        if (frameFiles.isEmpty()) return@withContext null

        val metaByRelPath = loadRunMetaMap(dir)
        val included = mutableListOf<Pair<File, String>>()
        val categoryCounts = LinkedHashMap<String, Int>()
        val manifestFrames = mutableListOf<JsonObject>()

        val frameBudget = (maxZipBytes - MANIFEST_RESERVE_BYTES).coerceAtLeast(1024L)
        var estimatedBytes = 0L

        val frameLimit = maxFrames.coerceAtLeast(1)
        for (file in frameFiles) {
            if (included.size >= frameLimit) break
            val len = file.length()
            if (len <= 0L || len > maxFrameBytes) continue
            if (estimatedBytes + len > frameBudget && included.isNotEmpty()) break
            if (estimatedBytes + len > frameBudget) continue

            val relUnderRun = file.relativeTo(dir).invariantSeparatorsPath
            val category = relUnderRun.substringBefore('/', missingDelimiterValue = "stuck")
            val zipEntryPath = "frames/$relUnderRun"
            included += file to zipEntryPath
            estimatedBytes += len
            categoryCounts[category] = (categoryCounts[category] ?: 0) + 1

            val storedMeta = metaByRelPath[relUnderRun]
            val frameObj = buildJsonObject {
                put("file", zipEntryPath)
                put("category", category)
                put("stage", scrubCaptureText(storedMeta?.get("stage")?.asStringOrEmpty() ?: "", dynamicSecrets))
                put("tag", scrubCaptureText(storedMeta?.get("tag")?.asStringOrEmpty() ?: file.nameWithoutExtension, dynamicSecrets))
                put("ts_ms", storedMeta?.get("ts")?.asLongOrZero() ?: file.lastModified())
                put("bytes", len)
                storedMeta?.get("meta")?.let { rawMeta ->
                    put("meta", scrubJsonElement(rawMeta, dynamicSecrets))
                }
            }
            manifestFrames += frameObj
        }

        if (included.isEmpty()) return@withContext null

        val manifestJson = buildJsonObject {
            put("schema_version", BUNDLE_SCHEMA_VERSION)
            put("run_id", safeRun)
            put("created_at_ms", clock())
            put("uid_masked", true)
            put("frame_count", included.size)
            put(
                "categories",
                buildJsonObject {
                    categoryCounts.forEach { (k, v) -> put(k, v) }
                },
            )
            put(
                "frames",
                buildJsonArray {
                    manifestFrames.forEach { add(it) }
                },
            )
        }.toString()

        val scrubbedManifest = scrubCaptureText(manifestJson, dynamicSecrets)
        val zipBytes = ByteArrayOutputStream().use { baos ->
            ZipOutputStream(baos).use { zip ->
                zip.setLevel(Deflater.DEFAULT_COMPRESSION)
                zip.putNextEntry(ZipEntry(MANIFEST_FILE))
                zip.write(scrubbedManifest.toByteArray(Charsets.UTF_8))
                zip.closeEntry()

                for ((file, entryPath) in included) {
                    zip.putNextEntry(ZipEntry(entryPath))
                    file.inputStream().buffered().use { it.copyTo(zip) }
                    zip.closeEntry()
                }
            }
            baos.toByteArray()
        }

        if (zipBytes.isEmpty() || zipBytes.size > maxZipBytes) return@withContext null
        RuntimeCaptureZipBundle(
            runId = safeRun,
            filename = "$BUNDLE_FILENAME_PREFIX$safeRun.zip",
            zipBytes = zipBytes,
            frameCount = included.size,
            categoryCounts = categoryCounts.toMap(),
        )
    }

    fun pendingRuns(): List<PendingRun> {
        val dirs = pendingDir.listFiles()?.filter { it.isDirectory } ?: return emptyList()
        return dirs.map { dir ->
            PendingRun(
                runId = dir.name,
                files = listMaskedImageFiles(dir).size,
                bytes = dirSize(dir),
                exported = File(dir, EXPORTED_MARKER).exists(),
                updatedAt = dir.lastModified(),
            )
        }.sortedByDescending { it.updatedAt }
    }

    private fun appendMetadata(
        safeRun: String,
        canonicalEvent: String,
        file: File,
        shot: PetitShot,
        at: Long,
        dynamicSecrets: Collection<String>,
    ) {
        val runDirFile = File(pendingDir, safeRun)
        val relUnderRoot = file.relativeTo(rootDir).invariantSeparatorsPath
        val relUnderRun = file.relativeTo(runDirFile).invariantSeparatorsPath
        val scrubbedStage = scrubCaptureText(shot.stage, dynamicSecrets)
        val scrubbedTag = scrubCaptureText(shot.tag, dynamicSecrets)
        val scrubbedMeta = shot.meta?.let { scrubJsonElement(it, dynamicSecrets) as? JsonObject }

        val entryJson = buildJsonObject {
            put("file", relUnderRoot)
            put("rel", relUnderRun)
            put("run", safeRun)
            put("ts", at)
            put("event", canonicalEvent)
            put("stage", scrubbedStage)
            put("tag", scrubbedTag)
            put("uid_masked", true)
            scrubbedMeta?.let { put("meta", it) }
        }.toString()

        synchronized(indexLock) {
            runCatching {
                rootDir.mkdirs()
                indexFile.appendText(entryJson + "\n", Charsets.UTF_8)
                File(runDirFile, RUN_META_FILE).appendText(entryJson + "\n", Charsets.UTF_8)
            }.onFailure { Timber.w(it, "DatasetCapture: metadata append failed") }
        }
    }

    private fun loadRunMetaMap(runDir: File): Map<String, JsonObject> {
        val metaFile = File(runDir, RUN_META_FILE)
        if (!metaFile.isFile) return emptyMap()
        val out = LinkedHashMap<String, JsonObject>()
        runCatching {
            metaFile.forEachLine(Charsets.UTF_8) { line ->
                if (line.isBlank()) return@forEachLine
                val obj = runCatching { META_JSON.parseToJsonElement(line).jsonObject }.getOrNull() ?: return@forEachLine
                val rel = obj["rel"]?.asStringOrEmpty().orEmpty()
                if (rel.isNotEmpty()) out[rel] = obj
            }
        }
        return out
    }

    private fun pruneOrphanIndexEntries() {
        synchronized(indexLock) {
            if (!indexFile.isFile) return
            val existingRuns = pendingDir.listFiles()?.filter { it.isDirectory }?.map { it.name }?.toSet().orEmpty()
            if (existingRuns.isEmpty()) {
                runCatching { indexFile.delete() }
                return
            }
            val kept = runCatching {
                indexFile.readLines(Charsets.UTF_8).filter { line ->
                    if (line.isBlank()) return@filter false
                    val obj = runCatching { META_JSON.parseToJsonElement(line).jsonObject }.getOrNull() ?: return@filter false
                    obj["run"]?.asStringOrEmpty() in existingRuns
                }
            }.getOrDefault(emptyList())
            runCatching {
                if (kept.isEmpty()) {
                    indexFile.delete()
                } else {
                    // 保留最新条目，防止 index.jsonl 膨胀
                    val trimmed = kept.takeLast(MAX_INDEX_LINES)
                    indexFile.writeText(trimmed.joinToString("\n", postfix = "\n"), Charsets.UTF_8)
                }
            }
        }
    }

    private fun listMaskedImageFiles(dir: File): List<File> =
        dir.walkTopDown()
            .filter {
                it.isFile &&
                    !it.name.startsWith(".") &&
                    it.extension.lowercase(Locale.ROOT) in IMAGE_EXTENSIONS
            }
            .toList()

    private fun dirSize(dir: File): Long =
        if (!dir.exists()) 0L else dir.walkTopDown().filter { it.isFile }.sumOf { it.length() }

    data class CaptureStats(val saved: Int, val limit: Int)

    /** 轮末压缩打包完成的单轮运行期脱敏截图 ZIP */
    data class RuntimeCaptureZipBundle(
        val runId: String,
        val filename: String,
        val zipBytes: ByteArray,
        val frameCount: Int,
        val categoryCounts: Map<String, Int>,
    ) {
        override fun equals(other: Any?): Boolean {
            if (this === other) return true
            if (other !is RuntimeCaptureZipBundle) return false
            return runId == other.runId &&
                filename == other.filename &&
                zipBytes.contentEquals(other.zipBytes) &&
                frameCount == other.frameCount &&
                categoryCounts == other.categoryCounts
        }

        override fun hashCode(): Int {
            var result = runId.hashCode()
            result = 31 * result + filename.hashCode()
            result = 31 * result + zipBytes.contentHashCode()
            result = 31 * result + frameCount
            result = 31 * result + categoryCounts.hashCode()
            return result
        }
    }

    data class PendingRun(
        val runId: String,
        val files: Int,
        val bytes: Long,
        val exported: Boolean,
        val updatedAt: Long,
    )

    companion object {
        const val PENDING_DIR = "pending"
        const val STAGING_DIR = ".staging"
        const val INDEX_FILE = "index.jsonl"
        const val RUN_META_FILE = "run_meta.jsonl"
        const val MANIFEST_FILE = "manifest.json"
        const val EXPORTED_MARKER = ".exported"
        const val UPLOAD_SETTLED_MARKER = ".upload_settled"
        const val BUNDLE_FILENAME_PREFIX = "runtime_capture_pack_"
        const val BUNDLE_SCHEMA_VERSION = 1

        /** 同 event+tag 采样限频窗口（10s）：避免卡住/鱼影连续刷屏 */
        const val THROTTLE_WINDOW_MS = 10_000L

        /** 单轮最大保留帧数（收紧到 32 张，兼顾 6 类场景覆盖与流量/磁盘边界） */
        const val MAX_PER_RUN = 32

        /** 单类事件单轮最大帧数：防止高频鱼影挤占卡住/掉头/过桥名额 */
        const val MAX_PER_CATEGORY_PER_RUN = 8

        /** 全局严格磁盘配额（128 MiB FIFO 淘汰，替代旧版 2 GiB，根治 Astra U03 爆盘风险） */
        const val MAX_TOTAL_BYTES = 128L * 1024 * 1024

        /** 单张涂黑压缩 JPEG 上限（250 KiB） */
        const val MAX_FRAME_BYTES = RunDiagnosticsStore.MAX_SCREENSHOT_BYTES

        /** 单轮上传 ZIP 上限（8 MiB，远低于单事件 20 MiB 限制） */
        const val MAX_UPLOAD_ZIP_BYTES = 8L * 1024 * 1024

        /** 单轮上传 ZIP 帧数硬上限（32 帧，对齐自建后端 media.rs MAX_SAMPLE_FRAMES） */
        const val MAX_UPLOAD_FRAMES = 32

        const val REDACTED_IP = "[REDACTED_IP]"

        private const val MANIFEST_RESERVE_BYTES = 64L * 1024
        private const val MAX_INDEX_BYTES = 1L * 1024 * 1024
        private const val MAX_INDEX_LINES = 2000
        private val IMAGE_EXTENSIONS = setOf("jpg", "jpeg", "png")

        private val META_JSON = Json { ignoreUnknownKeys = true; isLenient = true }
        private val IPV4_RE = Regex(
            """(?<![\d.])(?:(?:25[0-5]|2[0-4]\d|1?\d?\d)\.){3}(?:25[0-5]|2[0-4]\d|1?\d?\d)(?![\d.])""",
        )
        private val IPV6_RE = Regex(
            """(?i)(?<![0-9a-f:])(?:[0-9a-f]{1,4}:){2,7}[0-9a-f]{1,4}(?![0-9a-f:])""",
        )

        internal fun safeSegment(raw: String): String =
            raw.trim().map { if (it.isLetterOrDigit() || it == '_' || it == '-') it else '_' }
                .joinToString("")
                .take(48)
                .ifEmpty { "shot" }

        /** 对采集元信息文本执行脱敏：叠加 TelemetryScrubber + IPv4/IPv6 剥离，保证 0 UID/Token/IP */
        fun scrubCaptureText(input: String, dynamicSecrets: Collection<String> = emptyList()): String {
            if (input.isEmpty()) return input
            var out = TelemetryScrubber.scrubText(input, dynamicSecrets)
            out = IPV4_RE.replace(out, REDACTED_IP)
            out = IPV6_RE.replace(out, REDACTED_IP)
            return out
        }

        /** 递归脱敏 JSON 元信息树：敏感键名整值替换，字符串值执行 [scrubCaptureText] */
        fun scrubJsonElement(
            element: JsonElement,
            dynamicSecrets: Collection<String> = emptyList(),
            depth: Int = 0,
        ): JsonElement {
            if (depth >= 6) return JsonPrimitive(scrubCaptureText(element.toString(), dynamicSecrets))
            return when (element) {
                is JsonNull -> JsonNull
                is JsonPrimitive -> {
                    if (element.isString) {
                        JsonPrimitive(scrubCaptureText(element.content, dynamicSecrets))
                    } else {
                        element
                    }
                }
                is JsonArray -> buildJsonArray {
                    element.forEach { add(scrubJsonElement(it, dynamicSecrets, depth + 1)) }
                }
                is JsonObject -> buildJsonObject {
                    element.forEach { (k, v) ->
                        val lower = k.trim().lowercase(Locale.ROOT)
                        when {
                            lower == "ip" || lower.endsWith("_ip") || lower.contains("ip_addr") ->
                                put(k, REDACTED_IP)
                            TelemetryScrubber.isSensitiveKey(k) ->
                                put(k, TelemetryScrubber.redactionForKey(k))
                            else ->
                                put(k, scrubJsonElement(v, dynamicSecrets, depth + 1))
                        }
                    }
                }
            }
        }
    }
}

private fun moveAtomically(src: File, dst: File): Boolean = runCatching {
    dst.parentFile?.mkdirs()
    try {
        Files.move(src.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE)
        true
    } catch (_: AtomicMoveNotSupportedException) {
        Files.move(src.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING)
        true
    }
}.getOrElse {
    src.renameTo(dst)
}

private fun JsonElement.asStringOrEmpty(): String =
    (this as? JsonPrimitive)?.content.orEmpty()

private fun JsonElement.asLongOrZero(): Long =
    (this as? JsonPrimitive)?.content?.toLongOrNull() ?: 0L

/**
 * 生产默认管线：解码暂存帧 → 100% 经 [UidMasker.maskBottomRightUid] 涂黑右下角 UID →
 * 沿画质/分辨率阶梯压缩为受控体积 JPEG（`<= maxBytes`）再写入持久化目录。
 */
private fun defaultMaskAndCompressToJpeg(rawFile: File, maskedOutFile: File, maxBytes: Int): Boolean =
    runCatching {
        val opts = BitmapFactory.Options().apply { inPreferredConfig = Bitmap.Config.ARGB_8888 }
        val decoded = BitmapFactory.decodeFile(rawFile.absolutePath, opts) ?: return false
        val masked = UidMasker.maskBottomRightUid(decoded)
        try {
            val encoded = RunDiagnosticsStore.selectCompressedPayload(
                width = masked.width,
                height = masked.height,
                maxBytes = maxBytes,
            ) { targetW, targetH, quality ->
                val working = if (targetW == masked.width && targetH == masked.height) {
                    masked
                } else {
                    Bitmap.createScaledBitmap(masked, targetW, targetH, true)
                }
                try {
                    ByteArrayOutputStream().use { out ->
                        if (!working.compress(Bitmap.CompressFormat.JPEG, quality, out)) {
                            ByteArray(0)
                        } else {
                            out.toByteArray()
                        }
                    }
                } finally {
                    if (working !== masked) working.recycle()
                }
            } ?: return false
            if (encoded.isEmpty() || encoded.size > maxBytes) return false
            maskedOutFile.parentFile?.mkdirs()
            FileOutputStream(maskedOutFile).use { it.write(encoded) }
            true
        } finally {
            if (masked !== decoded) masked.recycle()
            decoded.recycle()
        }
    }.getOrElse {
        Timber.w(it, "DatasetCapture: mask/compress failed for %s", maskedOutFile.name)
        false
    }
