package com.aliothmoon.maafw.dataset

import io.github.huanxin886.petitmeow.core.json.AppJson
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.media.EncodedScreenshot
import com.aliothmoon.maafw.media.OutputImageFormat
import com.aliothmoon.maafw.media.ScreenshotPipeline
import com.aliothmoon.maafw.media.ScreenshotProfile
import com.aliothmoon.maafw.runner.PetitShot
import com.aliothmoon.maafw.telemetry.TelemetryScrubber
import io.github.huanxin886.petitmeow.core.crypto.sha256Hex
import java.io.File
import java.io.FileOutputStream
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.util.Locale
import java.util.UUID
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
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
 * 运行期 12 类脱敏截图的内存内涂黑强压缩与本地导出缓存存储：`files/datasets/pending/<runId>/<event>/<seq>_<tag>.<ext>`
 *
 * 硬约束（统一在存储层闭环，调用方不需要各自判重或脱敏）：
 * 1. **内存内涂黑强压缩、绝不在 `.staging/` 落盘未涂黑原图**：原始截帧直接进内存（跨进程 IPC
 *    需要文件路径中转时仅在持久化目录外的瞬时文件停留，读入内存后 `finally` 立即销毁），在内存内完成
 *    `UidMasker.maskBottomRightUid` 100% 涂黑 → 等比缩放（最长边 `<= 960px`）→ 阶梯高压缩编码
 *    （API 30+ 优先 `WEBP_LOSSY` `82->72->60->48`，API 28-29 回退 JPEG `78->66->54->42`，目标 `<= 112 KiB`，
 *    严格小于后端 `512 KiB` 上限）；对 `mimeType`/`ext` 一致性做 fail-closed 校验后，仅把已涂黑压缩字节
 *    交付给单图连续直传队列与用户显式本地导出缓存。
 * 2. **分级限频与单轮上限**：同一 `event+tag` 在窗口内只留 1 帧（常规 10s，稀缺重训类 `beachcombing` / `woodcut`
 *    默认 6s）；单类上限防高频鱼影挤占名额（常规默认 8 帧，稀缺重训类默认 16 帧）；单轮总上限 [maxPerRun]（默认 48 张）。
 * 3. **防爆盘 FIFO 配额**：全局严格 `<= maxTotalBytes`（默认 128 MiB），每次落盘与轮末均执行
 *    FIFO 淘汰（优先回收已导出/已结算目录，仍超限时按修改时间淘汰最旧轮次），杜绝无限积压。
 * 4. **元信息零敏感泄露**：写入 `run_meta.jsonl`、`index.jsonl` 与请求头元信息前均剥离 UID / Token / IP / 路径。
 */
class DatasetCaptureStore(
    private val rootDir: File,
    private val clock: () -> Long = System::currentTimeMillis,
    private val throttleWindowMs: Long = THROTTLE_WINDOW_MS,
    private val maxPerRun: Int = MAX_PER_RUN,
    private val maxPerCategoryPerRun: Int = MAX_PER_CATEGORY_PER_RUN,
    private val priorityThrottleWindowMs: Long = if (throttleWindowMs == THROTTLE_WINDOW_MS) {
        PRIORITY_THROTTLE_WINDOW_MS
    } else {
        throttleWindowMs
    },
    private val priorityMaxPerCategoryPerRun: Int = if (maxPerCategoryPerRun == MAX_PER_CATEGORY_PER_RUN) {
        MAX_PRIORITY_CATEGORY_PER_RUN
    } else {
        maxPerCategoryPerRun
    },
    private val maxTotalBytes: Long = MAX_TOTAL_BYTES,
    private val maxFrameBytes: Int = MAX_FRAME_BYTES,
    private val maxLongSidePx: Int = MAX_LONG_SIDE_PX,
    /** 内存内接收原始帧字节 → 100% 右下角 UID 涂黑 + 缩放 + 阶梯高压缩输出 [EncodedScreenshot]；返回 null/空/超限或 mime/ext 失配时 fail-closed 丢弃该帧 */
    private val encodeFrame: (rawBytes: ByteArray) -> EncodedScreenshot? = { raw ->
        defaultEncodeTelemetryOptimizeFrame(raw, maxFrameBytes, maxLongSidePx)
    },
    /** 仅在对接需要路径的跨进程 IPC 回调时用于毫秒级中转，严禁落入 `rootDir/.staging/` 或 `maafw.log` 目录 */
    private val ephemeralDirProvider: () -> File = ::defaultEphemeralFrameDir,
) {
    private val pendingDir = File(rootDir, PENDING_DIR)
    private val legacyStagingDir = File(rootDir, STAGING_DIR)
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
     * 为一次运行期事件留存 1 张已涂黑右下角 UID 的强压缩图（兼容仅关心落盘文件的调用方）。
     * 被节流/配额挡下、截帧失败或涂黑压缩失败时返回 null，且绝不在 `.staging/` 创建或残留未涂黑原图。
     */
    suspend fun capture(
        runId: String,
        shot: PetitShot,
        saveCurrentFrame: suspend (String) -> Boolean,
        dynamicSecrets: Collection<String> = emptyList(),
    ): File? = captureFrame(runId, shot, saveCurrentFrame, dynamicSecrets)?.file

    /**
     * 通过 RunnerPort 回调采集原始帧并立即读入内存，销毁瞬时中转文件后在内存内完成 UID 涂黑与强压缩，
     * 返回包含已涂黑编码字节、动态 MIME 与 SHA-256 的 [CapturedFrame] 供单图连续直传，同时原子写入本地导出缓存。
     */
    suspend fun captureFrame(
        runId: String,
        shot: PetitShot,
        saveCurrentFrame: suspend (String) -> Boolean,
        dynamicSecrets: Collection<String> = emptyList(),
    ): CapturedFrame? = captureInternal(
        runId = runId,
        shot = shot,
        rawBytesProvider = { acquireRawBytes(saveCurrentFrame) },
        dynamicSecrets = dynamicSecrets,
    )

    /**
     * 纯内存入口：直接接收原始帧字节，零原图磁盘写入，内存内完成 UID 涂黑与强压缩后再落本地导出缓存并返回 [CapturedFrame]。
     */
    suspend fun captureFromBytes(
        runId: String,
        shot: PetitShot,
        rawBytes: ByteArray,
        dynamicSecrets: Collection<String> = emptyList(),
    ): CapturedFrame? {
        if (rawBytes.isEmpty()) return null
        return captureInternal(
            runId = runId,
            shot = shot,
            rawBytesProvider = { rawBytes },
            dynamicSecrets = dynamicSecrets,
        )
    }

    private suspend fun captureInternal(
        runId: String,
        shot: PetitShot,
        rawBytesProvider: suspend () -> ByteArray?,
        dynamicSecrets: Collection<String>,
    ): CapturedFrame? {
        val now = clock()
        val safeRun = safeSegment(runId)
        val canonicalEvent = shot.category?.wireName ?: safeSegment(shot.event)
        val safeTag = safeSegment(shot.tag)
        val throttleKey = "$safeRun|$canonicalEvent|$safeTag"
        val categoryKey = "$safeRun|$canonicalEvent"
        val effectiveFrameLimit = maxFrameBytes.coerceIn(1, BACKEND_MAX_FRAME_BYTES)
        val isPriorityCategory = canonicalEvent in PRIORITY_CATEGORIES
        val effectiveThrottleWindowMs = if (isPriorityCategory) priorityThrottleWindowMs else throttleWindowMs
        val effectiveCategoryCap = if (isPriorityCategory) priorityMaxPerCategoryPerRun else maxPerCategoryPerRun

        val seq = lock.withLock {
            val prev = lastCaptureAt[throttleKey]
            if (prev != null && now - prev < effectiveThrottleWindowMs) return null
            val saved = perRunCount[safeRun] ?: 0
            if (saved >= maxPerRun) return null
            val catSaved = perCategoryCount[categoryKey] ?: 0
            if (catSaved >= effectiveCategoryCap) return null

            lastCaptureAt[throttleKey] = now
            perRunCount[safeRun] = saved + 1
            perCategoryCount[categoryKey] = catSaved + 1
            val next = (seqByRun[safeRun] ?: 0) + 1
            seqByRun[safeRun] = next
            next
        }

        val nonce = UUID.randomUUID().toString().take(8)
        var target: File? = null
        var atomicTmp: File? = null
        var committed = false
        var compressedBytes: ByteArray? = null
        var validatedFormat: OutputImageFormat? = null
        try {
            val rawBytes = rawBytesProvider() ?: return null
            if (rawBytes.isEmpty()) return null

            val encoded = runCatching { encodeFrame(rawBytes) }.getOrNull() ?: return null
            val format = validateEncodedFormat(encoded) ?: run {
                Timber.w(
                    "DatasetCapture: dropped frame with mismatched or unsupported format mime=%s ext=%s",
                    encoded.mimeType,
                    encoded.ext,
                )
                return null
            }
            if (encoded.bytes.isEmpty() || encoded.bytes.size > effectiveFrameLimit) return null
            compressedBytes = encoded.bytes
            validatedFormat = format

            // 仅把内存内已完成 100% UID 涂黑与强压缩的字节原子落入 pending/ 供本地手动导出；绝不创建 .staging/
            val targetDir = File(pendingDir, "$safeRun/$canonicalEvent").apply { mkdirs() }
            val dest = File(targetDir, String.format(Locale.US, "%04d_%s.%s", seq, safeTag, format.ext))
            val tmp = File(targetDir, String.format(Locale.US, ".masked_%04d_%s_%s.%s.tmp", seq, safeTag, nonce, format.ext))
            target = dest
            atomicTmp = tmp
            FileOutputStream(tmp).use { it.write(encoded.bytes) }
            if (!moveAtomically(tmp, dest) || !dest.isFile || dest.length() <= 0L) {
                return null
            }
            committed = true
        } finally {
            if (!committed) {
                runCatching { atomicTmp?.delete() }
                runCatching { target?.delete() }
                lock.withLock {
                    perRunCount[safeRun] = ((perRunCount[safeRun] ?: 1) - 1).coerceAtLeast(0)
                    perCategoryCount[categoryKey] = ((perCategoryCount[categoryKey] ?: 1) - 1).coerceAtLeast(0)
                }
            }
        }

        val finalTarget = target
        val finalBytes = compressedBytes
        val finalFormat = validatedFormat
        val scrubbedStage = scrubCaptureText(shot.stage, dynamicSecrets)
        val scrubbedTag = scrubCaptureText(shot.tag, dynamicSecrets)
        val scrubbedMeta = shot.meta?.let { scrubJsonElement(it, dynamicSecrets) as? JsonObject }
        appendMetadata(
            safeRun = safeRun,
            canonicalEvent = canonicalEvent,
            file = finalTarget,
            scrubbedStage = scrubbedStage,
            scrubbedTag = scrubbedTag,
            scrubbedMeta = scrubbedMeta,
            contentType = finalFormat.mimeType,
            at = now,
        )
        sweepQuota(protectRunId = safeRun)
        if (!finalTarget.isFile) return null
        return CapturedFrame(
            runId = safeRun,
            category = shot.category?.wireName.orEmpty(),
            stage = scrubbedStage,
            tag = scrubbedTag,
            contentType = finalFormat.mimeType,
            imageBytes = finalBytes,
            sha256 = sha256Hex(finalBytes),
            capturedAtMs = now,
            file = finalTarget,
            meta = scrubbedMeta,
        )
    }

    /**
     * 跨进程 IPC 仅接受文件路径时，使用独立于 `datasets/` 与 `log/` 的瞬时文件接收原图，
     * 立即读入内存并在 `finally` 中同步删除，避免在持久化目录留下未涂黑原图。
     */
    private suspend fun acquireRawBytes(saveCurrentFrame: suspend (String) -> Boolean): ByteArray? {
        val tmpDir = ephemeralDirProvider().apply { mkdirs() }
        val tmpFile = File(tmpDir, ".cap_${UUID.randomUUID().toString().take(12)}.tmp")
        return try {
            if (!saveCurrentFrame(tmpFile.absolutePath) || !tmpFile.isFile || tmpFile.length() <= 0L) {
                null
            } else {
                tmpFile.readBytes().takeIf { it.isNotEmpty() }
            }
        } finally {
            runCatching { tmpFile.delete() }
        }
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

    /** 清理历史遗留的 `.staging/` 目录及异常退出可能残留的瞬时中转文件（本版本永不创建 `.staging/`） */
    fun purgeStaging(): Int {
        var removed = 0
        if (legacyStagingDir.exists()) {
            val count = legacyStagingDir.listFiles()?.size ?: 1
            if (legacyStagingDir.deleteRecursively()) {
                removed += count.coerceAtLeast(1)
            }
        }
        val ephemeral = runCatching { ephemeralDirProvider() }.getOrNull()
        if (ephemeral != null && ephemeral.isDirectory) {
            ephemeral.listFiles()?.forEach { f ->
                if (f.isFile && f.name.startsWith(".cap_") && f.delete()) {
                    removed++
                }
            }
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
     * 1) 顺手清理旧版遗留 `.staging/` 与异常残留瞬时文件；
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

    /** 撤回同意或用户主动清空时调用：立即删除所有遗留暂存文件、待导出轮次与索引 */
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
        scrubbedStage: String,
        scrubbedTag: String,
        scrubbedMeta: JsonObject?,
        contentType: String,
        at: Long,
    ) {
        val runDirFile = File(pendingDir, safeRun)
        val relUnderRoot = file.relativeTo(rootDir).invariantSeparatorsPath
        val relUnderRun = file.relativeTo(runDirFile).invariantSeparatorsPath

        val entryJson = buildJsonObject {
            put("file", relUnderRoot)
            put("rel", relUnderRun)
            put("run", safeRun)
            put("ts", at)
            put("event", canonicalEvent)
            put("stage", scrubbedStage)
            put("tag", scrubbedTag)
            put("content_type", contentType)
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
                    (obj["run"]?.asStringOrEmpty() ?: "") in existingRuns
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

    /** 内存内已完成 UID 涂黑与强压缩的单帧运行期样本，可直接交由通道 3 单图连续直传 */
    data class CapturedFrame(
        val runId: String,
        val category: String,
        val stage: String,
        val tag: String,
        val contentType: String,
        val imageBytes: ByteArray,
        val sha256: String,
        val capturedAtMs: Long,
        val file: File,
        val meta: JsonObject? = null,
    ) {
        override fun equals(other: Any?): Boolean {
            if (this === other) return true
            if (other !is CapturedFrame) return false
            return runId == other.runId &&
                category == other.category &&
                stage == other.stage &&
                tag == other.tag &&
                contentType == other.contentType &&
                imageBytes.contentEquals(other.imageBytes) &&
                sha256 == other.sha256 &&
                capturedAtMs == other.capturedAtMs &&
                file == other.file &&
                meta == other.meta
        }

        override fun hashCode(): Int {
            var result = runId.hashCode()
            result = 31 * result + category.hashCode()
            result = 31 * result + stage.hashCode()
            result = 31 * result + tag.hashCode()
            result = 31 * result + contentType.hashCode()
            result = 31 * result + imageBytes.contentHashCode()
            result = 31 * result + sha256.hashCode()
            result = 31 * result + capturedAtMs.hashCode()
            result = 31 * result + file.hashCode()
            result = 31 * result + (meta?.hashCode() ?: 0)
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
        const val EXPORTED_MARKER = ".exported"
        const val UPLOAD_SETTLED_MARKER = ".upload_settled"
        const val CONTENT_TYPE_JPEG = "image/jpeg"
        const val CONTENT_TYPE_WEBP = "image/webp"

        /** 同 event+tag 采样限频窗口（10s）：避免卡住/鱼影连续刷屏 */
        const val THROTTLE_WINDOW_MS = 10_000L

        /** 单轮最大保留帧数（48 张，兼顾 12 类场景覆盖与稀缺重训类吞吐） */
        const val MAX_PER_RUN = 48

        /** 单类事件单轮最大帧数：防止高频鱼影挤占卡住/掉头/过桥名额 */
        const val MAX_PER_CATEGORY_PER_RUN = 8

        /** 稀缺重训高优先分类：赶海与砍树自然出现频次较低，在默认配额构造下赋予更高单轮名额与更短节流窗口 */
        val PRIORITY_CATEGORIES: Set<String> = setOf("beachcombing", "woodcut")

        /** 稀缺重训高优先分类单轮最大帧数（仅默认构造时生效） */
        const val MAX_PRIORITY_CATEGORY_PER_RUN = 16

        /** 稀缺重训高优先分类限频窗口（6s，仅默认构造时生效） */
        const val PRIORITY_THROTTLE_WINDOW_MS = 6_000L

        /** 全局严格磁盘配额（128 MiB FIFO 淘汰，杜绝无限积压） */
        const val MAX_TOTAL_BYTES = 128L * 1024 * 1024

        /** 轻量化单图最长边上限（960px，等比缩放保持视觉特征清晰且大幅降载） */
        const val MAX_LONG_SIDE_PX = 960

        /** 单张涂黑强压缩目标硬上限（112 KiB，落于 80..120 KiB 目标区间且远低于后端 512 KiB 限制） */
        const val MAX_FRAME_BYTES = 112 * 1024

        /** 自建后端 `/ingest/v1/optimize-images` 协议允许的单图硬上限（512 KiB） */
        const val BACKEND_MAX_FRAME_BYTES = 512 * 1024

        /** 轻量化阶梯 JPEG 压缩画质档位 */
        val LIGHT_JPEG_QUALITY_STEPS = ScreenshotProfile.TELEMETRY_OPTIMIZE.qualitySteps

        const val REDACTED_IP = "[REDACTED_IP]"

        private const val MAX_INDEX_BYTES = 1L * 1024 * 1024
        private const val MAX_INDEX_LINES = 2000
        private val IMAGE_EXTENSIONS = setOf("jpg", "jpeg", "png", "webp")

        private val META_JSON = AppJson.Lenient
        private val IPV4_RE = Regex(
            """(?<![\d.])(?:(?:25[0-5]|2[0-4]\d|1?\d?\d)\.){3}(?:25[0-5]|2[0-4]\d|1?\d?\d)(?![\d.])""",
        )
        private val IPV6_RE = Regex(
            """(?i)(?<![0-9a-f:])(?:[0-9a-f]{1,4}:){2,7}[0-9a-f]{1,4}(?![0-9a-f:])""",
        )

        internal fun safeSegment(raw: String): String =
            raw.trim().map { if (it.isLetterOrDigit() || it == '_' || it == '-') it else '_' }
                .joinToString("")
                .take(64)
                .ifEmpty { "shot" }

        /**
         * 严格白名单校验编码结果的 `mimeType` 与 `ext` 一致性（fail-closed）：
         * 仅接受与 [OutputImageFormat] 1:1 匹配的 `(image/webp, webp)` 与 `(image/jpeg, jpg)`，
         * 阻断因 MIME/魔数失配导致的后端 HTTP 400 静默丢帧及非法扩展名路径穿越。
         */
        internal fun validateEncodedFormat(encoded: EncodedScreenshot): OutputImageFormat? {
            val normalizedMime = encoded.mimeType.trim().lowercase(Locale.ROOT)
            val normalizedExt = encoded.ext.trim().lowercase(Locale.ROOT)
            return OutputImageFormat.entries.firstOrNull { fmt ->
                fmt.mimeType == normalizedMime && fmt.ext == normalizedExt
            }
        }

        /** 按最长边 [maxLongSidePx]（默认 960px）等比缩放尺寸，委托 [ScreenshotPipeline]。 */
        internal fun scaleDimensionsToMaxLongSide(
            width: Int,
            height: Int,
            maxLongSidePx: Int = MAX_LONG_SIDE_PX,
        ): Pair<Int, Int> = ScreenshotPipeline.scaleDimensionsToMaxLongSide(width, height, maxLongSidePx)

        /**
         * 纯 JVM 可单测的轻量化阶梯压缩选择器（委托 [ScreenshotPipeline]，保持 `78->66->54->42` 与 `<= 112 KiB` 契约）。
         */
        internal fun selectLightCompressedPayload(
            width: Int,
            height: Int,
            targetMaxBytes: Int = MAX_FRAME_BYTES,
            maxLongSidePx: Int = MAX_LONG_SIDE_PX,
            encode: (targetW: Int, targetH: Int, quality: Int) -> ByteArray?,
        ): ByteArray? = ScreenshotPipeline.selectCompressedPayload(
            width = width,
            height = height,
            profile = ScreenshotProfile.TELEMETRY_OPTIMIZE,
            maxBytesOverride = targetMaxBytes.coerceAtMost(BACKEND_MAX_FRAME_BYTES),
            maxLongSideOverride = maxLongSidePx,
            capInitialLongSide = true,
            encode = encode,
        )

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

private fun defaultEphemeralFrameDir(): File {
    val externalRoot = runCatching { AppPaths.ROOT }.getOrNull()
    if (externalRoot != null) {
        // 落在外部私有根的独立隐藏目录：特权 shell(uid=2000) 与主进程均可读写，且彻底避开 log/（防 #631）与 debug/（防导出扫入）
        val candidate = File(externalRoot, ".ephemeral_frame")
        if (candidate.isDirectory || candidate.mkdirs()) {
            return candidate
        }
    }
    return File(System.getProperty("java.io.tmpdir") ?: ".", "petit_ephemeral_frame")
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

/**
 * 生产默认纯内存管线：统一委托 [ScreenshotPipeline.processForTelemetryOptimizeEncoded]，
 * 保证 100% 右下角 UID 涂黑、等比缩放（`<= maxLongSidePx`）与 API 30+ WebP / API 28-29 JPEG 阶梯压缩（`<= targetMaxBytes`）。
 */
private fun defaultEncodeTelemetryOptimizeFrame(
    rawBytes: ByteArray,
    targetMaxBytes: Int,
    maxLongSidePx: Int,
): EncodedScreenshot? = ScreenshotPipeline.processForTelemetryOptimizeEncoded(
    rawBytes = rawBytes,
    maxBytes = targetMaxBytes.coerceAtMost(DatasetCaptureStore.BACKEND_MAX_FRAME_BYTES),
    maxLongSidePx = maxLongSidePx,
)
