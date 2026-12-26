package com.aliothmoon.maafw.dataset

import android.content.Context
import android.net.Uri
import java.io.File
import java.io.FilterOutputStream
import java.io.OutputStream
import java.util.Locale
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import timber.log.Timber

/**
 * 把本机已涂黑的运行期样本目录打成 ZIP 交给 SAF（用户手动导出，透明可控）。
 *
 * 仅打包 `pending/<runId>/` 下在内存内完成 UID 涂黑与强压缩的图片及脱敏 `index.jsonl` / `run_meta.jsonl`，
 * 跳过一切隐藏标记与临时文件。本路径仅面向本地 SAF 导出（受 [MAX_ZIP_BYTES] = 8 MiB 体积上限保护，
 * 不走后端 `/ingest/v1/optimize-images/pack` 32 帧整包上传接口）；导出成功后对完整导出的轮次打 `.exported` 标记，
 * 下次启动运行或触发配额回收时优先释放空间。
 */
object DatasetExport {
    private val IMAGE_EXTENSIONS = setOf("jpg", "jpeg", "png", "webp")

    /** U03：单次导出 ZIP 体积上限（8 MiB），防止大量样本撑爆导出流或内存 */
    const val MAX_ZIP_BYTES: Long = 8L * 1024L * 1024L

    data class Result(
        val files: Int,
        val bytes: Long,
        val runs: Int,
        val truncatedFiles: Int = 0,
    )

    suspend fun export(
        context: Context,
        rootDir: File,
        targetUri: Uri,
        io: CoroutineDispatcher = Dispatchers.IO,
    ): Result? = withContext(io) {
        val pending = File(rootDir, DatasetCaptureStore.PENDING_DIR)
        if (listExportableImages(rootDir, pending).second.isEmpty()) return@withContext null

        val opened = runCatching {
            context.contentResolver.openOutputStream(targetUri)
        }.getOrNull() ?: return@withContext null

        opened.use { out ->
            exportToStream(rootDir, out)
        }
    }

    /** 纯 JVM 可测试的 ZIP 导出实现：写入已涂黑帧与脱敏索引（受 [maxZipBytes] 上限约束），成功后为完整导出的轮次打 `.exported` 标记 */
    fun exportToStream(
        rootDir: File,
        outputStream: OutputStream,
        maxZipBytes: Long = MAX_ZIP_BYTES,
    ): Result? {
        val pending = File(rootDir, DatasetCaptureStore.PENDING_DIR)
        val (runs, images) = listExportableImages(rootDir, pending)
        if (images.isEmpty()) return null

        val capBytes = maxZipBytes.coerceAtLeast(1L)
        val countingOut = CountingOutputStream(outputStream.buffered())
        var exportedFiles = 0
        var truncatedFiles = 0
        var bytes = 0L
        val truncatedRuns = HashSet<File>()
        val includedRuns = HashSet<File>()

        ZipOutputStream(countingOut).use { zip ->
            for (file in images) {
                val runDir = runs.firstOrNull { file.toPath().startsWith(it.toPath()) }
                val fileSize = file.length().coerceAtLeast(0L)
                // 预估写入后是否超出 8 MiB ZIP 上限（同时兼顾已写入压缩字节与当前文件大小）
                if (countingOut.count + fileSize > capBytes || bytes + fileSize > capBytes) {
                    truncatedFiles++
                    if (runDir != null) truncatedRuns += runDir
                    continue
                }
                val entryName = file.relativeTo(rootDir).invariantSeparatorsPath
                zip.putNextEntry(ZipEntry(entryName))
                file.inputStream().buffered().use { it.copyTo(zip) }
                zip.closeEntry()
                zip.flush()
                exportedFiles++
                bytes += fileSize
                if (runDir != null) includedRuns += runDir
            }
            for (dir in runs) {
                val runMeta = File(dir, DatasetCaptureStore.RUN_META_FILE)
                if (runMeta.isFile && countingOut.count + runMeta.length() <= capBytes) {
                    val entryName = runMeta.relativeTo(rootDir).invariantSeparatorsPath
                    zip.putNextEntry(ZipEntry(entryName))
                    runMeta.inputStream().buffered().use { it.copyTo(zip) }
                    zip.closeEntry()
                }
            }
            val index = File(rootDir, DatasetCaptureStore.INDEX_FILE)
            if (index.isFile && countingOut.count + index.length() <= capBytes) {
                zip.putNextEntry(ZipEntry(DatasetCaptureStore.INDEX_FILE))
                index.inputStream().buffered().use { it.copyTo(zip) }
                zip.closeEntry()
            }
        }

        // 仅对本轮全部图片均已导出的目录打 `.exported` 标记，被截断的轮次保留待后续重试
        val fullyExportedRuns = runs.filter { it in includedRuns && it !in truncatedRuns }
        fullyExportedRuns.forEach { dir ->
            runCatching { File(dir, DatasetCaptureStore.EXPORTED_MARKER).createNewFile() }
        }
        Timber.i(
            "DatasetExport: %d files / %d bytes / %d runs (truncated=%d)",
            exportedFiles,
            bytes,
            includedRuns.size,
            truncatedFiles,
        )
        return Result(
            files = exportedFiles,
            bytes = bytes,
            runs = includedRuns.size,
            truncatedFiles = truncatedFiles,
        )
    }

    private class CountingOutputStream(out: OutputStream) : FilterOutputStream(out) {
        var count: Long = 0L
            private set

        override fun write(b: Int) {
            out.write(b)
            count++
        }

        override fun write(b: ByteArray, off: Int, len: Int) {
            out.write(b, off, len)
            count += len
        }
    }

    private fun listExportableImages(rootDir: File, pending: File): Pair<List<File>, List<File>> {
        val runs = pending.listFiles()?.filter { it.isDirectory }.orEmpty()
        val images = runs.flatMap { dir ->
            dir.walkTopDown()
                .filter {
                    it.isFile &&
                        !it.name.startsWith(".") &&
                        it.extension.lowercase(Locale.ROOT) in IMAGE_EXTENSIONS
                }
                .sortedBy { it.relativeTo(rootDir).invariantSeparatorsPath }
                .toList()
        }
        return runs to images
    }

    /** 主动清空本机全部缓存样本（含待传队列、暂存原图与索引） */
    suspend fun clearAll(rootDir: File, io: CoroutineDispatcher = Dispatchers.IO): Int =
        withContext(io) {
            DatasetCaptureStore(rootDir).clearAllPending()
        }
}
