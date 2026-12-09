package com.aliothmoon.maafw.dataset

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import com.aliothmoon.maafw.capability.UidMasker
import com.aliothmoon.maafw.runner.PetitShot
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FileOutputStream
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import timber.log.Timber

/**
 * 训练数据落盘：`files/datasets/pending/<runId>/<event>/<seq>_<tag>.png`
 *
 * 三条硬约束，都在这里统一处理，调用点不需要自己判：
 * - **遮 UID**：右下角昵称/UID 涂黑后再存，与遥测截图口径一致
 * - **节流**：同一 `event+tag` 在 [throttleWindowMs] 内只留一帧。卡住与鱼影都会连续命中，
 *   不节流一次卡死就能写出上千张同构图
 * - **配额**：单轮 [maxPerRun] 张、全局 [maxTotalBytes] 字节，超了从最旧的 run 目录删起
 *
 * 存储是 `pending`：导出成功后写 `.exported` 标记，下次开始运行前由 [cleanupExported] 清掉。
 * 未导出的数据不会被动删——用户还没拿走的东西不能替他决定丢弃。
 */
class DatasetCaptureStore(
    private val rootDir: File,
    private val clock: () -> Long = System::currentTimeMillis,
    private val throttleWindowMs: Long = THROTTLE_WINDOW_MS,
    private val maxPerRun: Int = MAX_PER_RUN,
    private val maxTotalBytes: Long = MAX_TOTAL_BYTES,
    /** 就地遮黑 UID 并重新压缩；返回 false 表示这张图不可用（解码失败/写盘失败） */
    private val maskInPlace: (File) -> Boolean = ::defaultMaskInPlace,
) {
    private val pendingDir = File(rootDir, PENDING_DIR)
    private val indexFile = File(rootDir, INDEX_FILE)
    private val lastCaptureAt = HashMap<String, Long>()
    private val perRunCount = HashMap<String, Int>()
    private val seqByRun = HashMap<String, Int>()
    private val lock = Mutex()
    private val indexLock = Any()

    val runDir: File get() = pendingDir

    /** 单轮内已被节流/配额挡下的次数，用于运行结束后的提示 */
    fun stats(runId: String): CaptureStats =
        CaptureStats(saved = perRunCount[runId] ?: 0, limit = maxPerRun)

    fun resetRun(runId: String) {
        perRunCount.remove(runId)
        seqByRun.remove(runId)
        lastCaptureAt.keys.removeAll { it.startsWith("$runId|") }
    }

    /**
     * 试着为 [shot] 留一帧。返回落盘文件；被节流/配额挡下或截帧失败返回 null。
     *
     * [saveCurrentFrame] 负责把当前缓存帧按已编码格式写到给定路径（走 runner 后端的截帧能力）。
     * 先写原图再就地遮黑，是为了不把 Bitmap 穿过 binder，也不需要 agent 侧多一份编码器。
     */
    suspend fun capture(
        runId: String,
        shot: PetitShot,
        saveCurrentFrame: suspend (String) -> Boolean,
    ): File? {
        val now = clock()
        val throttleKey = "$runId|${shot.event}|${shot.tag}"
        val seq = lock.withLock {
            val prev = lastCaptureAt[throttleKey]
            if (prev != null && now - prev < throttleWindowMs) return null
            val saved = perRunCount[runId] ?: 0
            if (saved >= maxPerRun) return null
            lastCaptureAt[throttleKey] = now
            perRunCount[runId] = saved + 1
            val next = (seqByRun[runId] ?: 0) + 1
            seqByRun[runId] = next
            next
        }

        val dir = File(pendingDir, "$runId/${safeSegment(shot.event)}").apply { mkdirs() }
        val target = File(dir, String.format("%04d_%s.png", seq, safeSegment(shot.tag)))

        if (!saveCurrentFrame(target.absolutePath)) {
            // 截帧失败不占配额：这一轮统计的是真正留下的样本
            lock.withLock {
                perRunCount[runId] = (perRunCount[runId] ?: 1) - 1
            }
            return null
        }
        if (!maskInPlace(target)) {
            target.delete()
            lock.withLock {
                perRunCount[runId] = (perRunCount[runId] ?: 1) - 1
            }
            return null
        }

        appendIndex(runId, target, shot, now)
        return target
    }

    /** 导出成功后调用：打标记，下次 [cleanupExported] 才会删 */
    fun markExported(runId: String) {
        val dir = File(pendingDir, runId)
        if (dir.isDirectory) {
            runCatching { File(dir, EXPORTED_MARKER).createNewFile() }
        }
    }

    /** 开始新一轮前调用：已导出过的目录直接删，未导出的保留 */
    fun cleanupExported(): Int {
        val dirs = pendingDir.listFiles()?.filter { it.isDirectory } ?: return 0
        var removed = 0
        for (dir in dirs) {
            if (!File(dir, EXPORTED_MARKER).exists()) continue
            if (dir.deleteRecursively()) removed++
        }
        return removed
    }

    /** 全局容量兜底：超了就按目录最后修改时间从旧到新删 */
    fun sweepQuota(): Long {
        var total = totalBytes()
        if (total <= maxTotalBytes) return total
        val dirs = pendingDir.listFiles()?.filter { it.isDirectory }
            ?.sortedBy { it.lastModified() } ?: return total
        for (dir in dirs) {
            if (total <= maxTotalBytes) break
            // 已导出的先删；未导出的只在真的超配额时才动
            val size = dirSize(dir)
            if (dir.deleteRecursively()) {
                total -= size
                Timber.i("DatasetCapture: quota reclaimed %s (%d bytes)", dir.name, size)
            }
        }
        return total
    }

    fun totalBytes(): Long = dirSize(pendingDir)

    /**
     * 把本轮样本压成 JPEG 供上传
     *
     * 训练侧看的是鱼影/石头/咬钩的细节，所以 quality 92（720×1600 约 200~300KB，
     * 与 PNG 相比几乎看不出差异）。[maxTotalBytes] 是单批上限，Sentry 默认单事件
     * 20MB，留出余量按 15MB 切。
     */
    suspend fun collectForUpload(
        runId: String,
        quality: Int = UPLOAD_JPEG_QUALITY,
        maxTotalBytes: Long = UPLOAD_BATCH_BYTES,
    ): List<UploadSample> = withContext(Dispatchers.IO) {
        val dir = File(pendingDir, runId)
        if (!dir.isDirectory) return@withContext emptyList()
        val out = mutableListOf<UploadSample>()
        var total = 0L
        for (file in dir.walkTopDown().filter { it.isFile && it.extension == "png" }.sortedBy { it.name }) {
            if (total >= maxTotalBytes) break
            val bytes = runCatching { compressToJpeg(file, quality) }.getOrNull() ?: continue
            if (bytes.isEmpty() || total + bytes.size > maxTotalBytes) break
            out += UploadSample(file.nameWithoutExtension + ".jpg", bytes)
            total += bytes.size
        }
        out
    }

    fun pendingRuns(): List<PendingRun> {
        val dirs = pendingDir.listFiles()?.filter { it.isDirectory } ?: return emptyList()
        return dirs.map { dir ->
            PendingRun(
                runId = dir.name,
                files = dir.walkTopDown().count { it.isFile && it.extension == "png" },
                bytes = dirSize(dir),
                exported = File(dir, EXPORTED_MARKER).exists(),
                updatedAt = dir.lastModified(),
            )
        }.sortedByDescending { it.updatedAt }
    }

    private fun appendIndex(runId: String, file: File, shot: PetitShot, at: Long) {
        val line = buildJsonObject {
            put("file", file.relativeTo(rootDir).invariantSeparatorsPath)
            put("run", runId)
            put("ts", at)
            put("event", shot.event)
            put("stage", shot.stage)
            put("tag", shot.tag)
            shot.meta?.let { put("meta", it) }
        }.toString()
        // 单行追加走同一把锁：并发写会让行交错，jsonl 就没法逐行解析了
        synchronized(indexLock) {
            runCatching {
                rootDir.mkdirs()
                indexFile.appendText(line + "\n")
            }.onFailure { Timber.w(it, "DatasetCapture: index.jsonl append failed") }
        }
    }

    private fun dirSize(dir: File): Long =
        dir.walkTopDown().filter { it.isFile }.sumOf { it.length() }

    data class CaptureStats(val saved: Int, val limit: Int)

    /** 待上传的压缩样本（JPEG） */
    data class UploadSample(val name: String, val bytes: ByteArray)

    data class PendingRun(
        val runId: String,
        val files: Int,
        val bytes: Long,
        val exported: Boolean,
        val updatedAt: Long,
    )

    companion object {
        const val PENDING_DIR = "pending"
        const val INDEX_FILE = "index.jsonl"
        const val EXPORTED_MARKER = ".exported"

        /** 同 event+tag 的采样间隔：一次卡死/一段鱼影只留一帧，够训练也够省盘 */
        const val THROTTLE_WINDOW_MS = 10_000L

        /** 单轮上限：按最坏情况（每 10s 一张 × 数小时）算，200 张已覆盖大多数场景 */
        const val MAX_PER_RUN = 200

        /** 全局上限；超了从最旧目录删起 */
        const val MAX_TOTAL_BYTES = 2L * 1024 * 1024 * 1024

        /** 上传压缩质量：训练要细节，92 在 720×1600 下约 200~300KB/张 */
        const val UPLOAD_JPEG_QUALITY = 92

        /** 单批上传上限（Sentry 默认单事件 20MB，留 5MB 余量） */
        const val UPLOAD_BATCH_BYTES = 15L * 1024 * 1024

        internal fun safeSegment(raw: String): String =
            raw.trim().map { if (it.isLetterOrDigit() || it == '_' || it == '-') it else '_' }
                .joinToString("")
                .take(32)
                .ifEmpty { "shot" }
    }
}

/** 默认实现：读回 PNG → 遮右下 UID → 无损重写；训练要细节，所以不用 JPEG */
private fun defaultMaskInPlace(file: File): Boolean = runCatching {
    val opts = BitmapFactory.Options().apply { inPreferredConfig = Bitmap.Config.ARGB_8888 }
    val decoded = BitmapFactory.decodeFile(file.absolutePath, opts) ?: return false
    val masked = UidMasker.maskBottomRightUid(decoded)
    FileOutputStream(file).use { out ->
        if (!masked.compress(Bitmap.CompressFormat.PNG, 100, out)) return false
    }
    if (masked !== decoded) masked.recycle()
    decoded.recycle()
    true
}.getOrElse {
    Timber.w(it, "DatasetCapture: mask failed for %s", file.name)
    false
}

/** 上传前把遮黑后的 PNG 压成 JPEG；训练侧不存 PNG 原图，省一半以上流量 */
private fun compressToJpeg(file: File, quality: Int): ByteArray {
    val opts = BitmapFactory.Options().apply { inPreferredConfig = Bitmap.Config.ARGB_8888 }
    val bitmap = BitmapFactory.decodeFile(file.absolutePath, opts) ?: return ByteArray(0)
    return try {
        ByteArrayOutputStream().use { out ->
            bitmap.compress(Bitmap.CompressFormat.JPEG, quality.coerceIn(1, 100), out)
            out.toByteArray()
        }
    } finally {
        bitmap.recycle()
    }
}

/** 供导出脚本与设置页共用的元数据行（字段名与 `index.jsonl` 对齐） */
data class DatasetIndexEntry(
    val file: String,
    val run: String,
    val ts: Long,
    val event: String,
    val stage: String,
    val tag: String,
    val meta: JsonObject?,
)
