package com.aliothmoon.maafw.dataset

import android.content.Context
import android.net.Uri
import java.io.File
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
 * 跳过一切隐藏标记与临时文件。导出成功后对对应轮次打 `.exported` 标记，
 * 下次启动运行或触发配额回收时优先释放空间。
 */
object DatasetExport {
    private val IMAGE_EXTENSIONS = setOf("jpg", "jpeg", "png", "webp")

    data class Result(val files: Int, val bytes: Long, val runs: Int)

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

    /** 纯 JVM 可测试的 ZIP 导出实现：写入所有已涂黑帧与脱敏索引，成功后为各轮打 `.exported` 标记 */
    fun exportToStream(rootDir: File, outputStream: OutputStream): Result? {
        val pending = File(rootDir, DatasetCaptureStore.PENDING_DIR)
        val (runs, images) = listExportableImages(rootDir, pending)
        if (images.isEmpty()) return null

        var bytes = 0L
        ZipOutputStream(outputStream.buffered()).use { zip ->
            for (file in images) {
                val entryName = file.relativeTo(rootDir).invariantSeparatorsPath
                zip.putNextEntry(ZipEntry(entryName))
                file.inputStream().buffered().use { it.copyTo(zip) }
                zip.closeEntry()
                bytes += file.length()
            }
            for (dir in runs) {
                val runMeta = File(dir, DatasetCaptureStore.RUN_META_FILE)
                if (runMeta.isFile) {
                    val entryName = runMeta.relativeTo(rootDir).invariantSeparatorsPath
                    zip.putNextEntry(ZipEntry(entryName))
                    runMeta.inputStream().buffered().use { it.copyTo(zip) }
                    zip.closeEntry()
                }
            }
            val index = File(rootDir, DatasetCaptureStore.INDEX_FILE)
            if (index.isFile) {
                zip.putNextEntry(ZipEntry(DatasetCaptureStore.INDEX_FILE))
                index.inputStream().buffered().use { it.copyTo(zip) }
                zip.closeEntry()
            }
        }

        // 完整写完 ZIP 才打标记：中途失败则保留样本待用户重试
        runs.forEach { dir ->
            runCatching { File(dir, DatasetCaptureStore.EXPORTED_MARKER).createNewFile() }
        }
        Timber.i("DatasetExport: %d files / %d bytes / %d runs", images.size, bytes, runs.size)
        return Result(files = images.size, bytes = bytes, runs = runs.size)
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
