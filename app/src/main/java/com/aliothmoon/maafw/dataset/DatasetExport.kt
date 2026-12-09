package com.aliothmoon.maafw.dataset

import android.content.Context
import android.net.Uri
import java.io.File
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import timber.log.Timber

/**
 * 把采集目录打成 zip 交给 SAF
 *
 * 打包的是 `pending/<runId>/` 与 `index.jsonl`：`index.jsonl` 是每张图的判决依据，
 * 没有它这批图在训练侧就只是无名帧，所以必须一起带走。
 *
 * 导出成功后对每个带图的 run 打 `.exported` 标记——下次开始运行前 [DatasetCaptureStore.cleanupExported]
 * 才会清掉，避免「表里已经导出、盘上还占着 2GB」。
 */
object DatasetExport {
    data class Result(val files: Int, val bytes: Long, val runs: Int)

    suspend fun export(
        context: Context,
        rootDir: File,
        targetUri: Uri,
        io: CoroutineDispatcher = Dispatchers.IO,
    ): Result? = withContext(io) {
        val pending = File(rootDir, DatasetCaptureStore.PENDING_DIR)
        val runs = pending.listFiles()?.filter { it.isDirectory }.orEmpty()
        val images = runs.flatMap { dir ->
            dir.walkTopDown().filter { it.isFile }.toList()
        }
        if (images.isEmpty()) return@withContext null

        var bytes = 0L
        val opened = runCatching {
            context.contentResolver.openOutputStream(targetUri)
        }.getOrNull() ?: return@withContext null

        opened.use { out ->
            ZipOutputStream(out.buffered()).use { zip ->
                for (file in images) {
                    val entryName = file.relativeTo(rootDir).invariantSeparatorsPath
                    zip.putNextEntry(ZipEntry(entryName))
                    file.inputStream().buffered().use { it.copyTo(zip) }
                    zip.closeEntry()
                    bytes += file.length()
                }
                val index = File(rootDir, DatasetCaptureStore.INDEX_FILE)
                if (index.isFile) {
                    zip.putNextEntry(ZipEntry(DatasetCaptureStore.INDEX_FILE))
                    index.inputStream().buffered().use { it.copyTo(zip) }
                    zip.closeEntry()
                }
            }
        }

        // 打完包才敢打标记：中途失败就让数据继续留在 pending 里
        runs.forEach { dir ->
            runCatching { File(dir, DatasetCaptureStore.EXPORTED_MARKER).createNewFile() }
        }
        Timber.i("DatasetExport: %d files / %d bytes / %d runs", images.size, bytes, runs.size)
        Result(files = images.size, bytes = bytes, runs = runs.size)
    }

    /** 主动清空：用户明确要求丢弃时才调，不做任何自动触发 */
    suspend fun clearAll(rootDir: File, io: CoroutineDispatcher = Dispatchers.IO): Int =
        withContext(io) {
            val pending = File(rootDir, DatasetCaptureStore.PENDING_DIR)
            val runs = pending.listFiles()?.filter { it.isDirectory }.orEmpty()
            val removed = runs.count { it.deleteRecursively() }
            runCatching { File(rootDir, DatasetCaptureStore.INDEX_FILE).delete() }
            removed
        }
}
