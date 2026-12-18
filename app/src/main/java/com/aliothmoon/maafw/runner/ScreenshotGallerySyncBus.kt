package com.aliothmoon.maafw.runner

import android.content.ContentResolver
import android.content.ContentValues
import android.content.Context
import android.media.MediaScannerConnection
import android.net.Uri
import android.os.Build
import android.os.Environment
import android.provider.MediaStore
import androidx.annotation.RequiresApi
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import java.io.File
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicBoolean
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.launch
import timber.log.Timber

const val PETIT_GALLERY_PREFIX = "@@PETIT:GALLERY@@ "

internal fun isPetitGalleryLine(line: String): Boolean =
    '\n' !in line && '\r' !in line && line.startsWith(PETIT_GALLERY_PREFIX)

internal fun parsePetitGalleryLine(line: String): String? =
    if (!isPetitGalleryLine(line)) {
        null
    } else {
        line.substring(PETIT_GALLERY_PREFIX.length).trim().ifEmpty { null }
    }

/**
 * 将 C++ agent 落盘到应用私有目录（Android/data/.../files/pi/overrides/...）的
 * 奇迹的盛宴 / 焕彩鱼获截图自动同步到系统公共相册（优先 `Pictures/PetitMeow`，
 * 异常机型回退 `Download/PetitMeow`），确保小米 HyperOS/MIUI、OPPO ColorOS、
 * vivo OriginOS、华为 HarmonyOS、三星 OneUI、原生 Android 相册都能直接看到并聚合为独立相册。
 *
 * 无论 Shizuku、Root 还是无障碍模式，均由 App 进程通过系统 MediaStore / MediaScanner 统一落盘，
 * 在 Android 10–17 下无需额外存储权限，也不会因为重复扫描产生重复照片。
 */
object ScreenshotGallerySyncBus {

    enum class ExportResult {
        SyncedToPictures,
        SyncedToDownloadsFallback,
        AlreadySynced,
        SkippedMissing,
        Failed,
    }

    private const val QUEUE_CAPACITY = 64
    private const val ALBUM_DIR_NAME = "PetitMeow"
    private const val MAX_RETRO_SCAN_DEPTH = 3

    private var scope: CoroutineScope = CoroutineScope(SupervisorJob() + MaaDispatchers.IO)
    private var ioDispatcher: CoroutineDispatcher = MaaDispatchers.IO
    private var queue: Channel<File> = Channel(capacity = QUEUE_CAPACITY)
    private var consumerJob: Job? = null
    private val syncedKeys = ConcurrentHashMap.newKeySet<String>()
    private val retroSyncTriggered = AtomicBoolean(false)

    @Volatile
    private var appContext: Context? = null

    /** 生产环境走系统 MediaStore；单测可注入纯 JVM 桩验证去重与派发 */
    @Volatile
    internal var exporter: ((File) -> ExportResult)? = null

    init {
        startConsumer()
    }

    private fun startConsumer() {
        consumerJob?.cancel()
        val channel = queue
        consumerJob = scope.launch(ioDispatcher) {
            for (file in channel) {
                runCatching { handleSync(file) }
                    .onFailure { err ->
                        if (err is CancellationException) throw err
                        Timber.w(err, "GallerySync: failed for %s", file.absolutePath)
                    }
            }
        }
    }

    /** Application.onCreate 中调用一次，绑定 Context 并在后台补同步历史上未进相册的截图 */
    fun configure(context: Context) {
        val app = context.applicationContext
        appContext = app
        if (exporter == null) {
            exporter = { file -> exportToSystemGallery(app, file) }
        }
        if (retroSyncTriggered.compareAndSet(false, true)) {
            scope.launch(ioDispatcher) {
                runCatching { syncExistingScreenshots() }
                    .onFailure { err ->
                        if (err is CancellationException) throw err
                        Timber.w(err, "GallerySync: retroactive scan failed")
                    }
            }
        }
    }

    /**
     * 在 agent stdout 回调里同步调用。
     * @return true 表示这行是相册同步协议行，调用方不要再当普通日志渲染
     */
    fun onGalleryLine(line: String): Boolean {
        if (!isPetitGalleryLine(line)) return false
        val path = parsePetitGalleryLine(line) ?: return true
        enqueue(File(path))
        return true
    }

    fun enqueue(file: File): Boolean {
        if (file.path.isBlank()) return false
        return queue.trySend(file).isSuccess
    }

    private fun syncExistingScreenshots() {
        val overridesDir = File(AppPaths.ROOT, "${AppFiles.PI_DIR}/overrides")
        val roots = listOf(
            File(overridesDir, "cooking_screenshots"),
            File(overridesDir, "fishing_screenshots"),
        )
        var queued = 0
        for (dir in roots) {
            if (!dir.isDirectory) continue
            dir.walkTopDown()
                .maxDepth(MAX_RETRO_SCAN_DEPTH)
                .filter { it.isFile && isSupportedImageFile(it) }
                .forEach { file ->
                    if (enqueue(file)) queued++
                }
        }
        if (queued > 0) {
            Timber.i("GallerySync: queued %d existing screenshot(s) for gallery sync", queued)
        }
    }

    private fun handleSync(file: File) {
        val fn = exporter ?: return
        if (!file.isFile || !file.canRead() || file.length() <= 0L) {
            return
        }
        val dedupKey = "${file.absolutePath}|${file.length()}|${file.lastModified()}"
        if (!syncedKeys.add(dedupKey)) {
            return
        }
        val result = fn(file)
        if (result == ExportResult.Failed) {
            syncedKeys.remove(dedupKey)
            Timber.w("GallerySync: export failed for %s", file.name)
        } else if (result == ExportResult.SyncedToPictures || result == ExportResult.SyncedToDownloadsFallback) {
            Timber.i("GallerySync: exported %s (%s)", file.name, result.name)
        }
    }

    internal fun isSupportedImageFile(file: File): Boolean {
        val ext = file.extension.lowercase()
        return ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "webp"
    }

    internal fun mimeTypeFor(file: File): String = when (file.extension.lowercase()) {
        "jpg", "jpeg" -> "image/jpeg"
        "webp" -> "image/webp"
        else -> "image/png"
    }

    private fun exportToSystemGallery(context: Context, sourceFile: File): ExportResult {
        if (!sourceFile.isFile || !sourceFile.canRead() || sourceFile.length() <= 0L) {
            return ExportResult.SkippedMissing
        }
        val mimeType = mimeTypeFor(sourceFile)
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            exportViaMediaStoreQ(context.contentResolver, sourceFile, mimeType)
        } else {
            exportLegacyPublicDir(context, sourceFile, mimeType)
        }
    }

    @RequiresApi(Build.VERSION_CODES.Q)
    private fun exportViaMediaStoreQ(
        resolver: ContentResolver,
        sourceFile: File,
        mimeType: String,
    ): ExportResult {
        val picturesRel = "${Environment.DIRECTORY_PICTURES}/$ALBUM_DIR_NAME"
        val imagesCollection = MediaStore.Images.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY)
        if (existsInMediaStoreQ(resolver, imagesCollection, sourceFile.name, picturesRel)) {
            return ExportResult.AlreadySynced
        }
        if (insertIntoMediaStoreQ(resolver, imagesCollection, sourceFile, mimeType, picturesRel, isImageCollection = true)) {
            return ExportResult.SyncedToPictures
        }

        // 部分定制 ROM 若禁止或异常拦截 Pictures 写入，自动回退到公共 Download/PetitMeow 目录
        val downloadsRel = "${Environment.DIRECTORY_DOWNLOADS}/$ALBUM_DIR_NAME"
        val downloadsCollection = MediaStore.Downloads.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY)
        if (existsInMediaStoreQ(resolver, downloadsCollection, sourceFile.name, downloadsRel)) {
            return ExportResult.AlreadySynced
        }
        return if (insertIntoMediaStoreQ(resolver, downloadsCollection, sourceFile, mimeType, downloadsRel, isImageCollection = false)) {
            ExportResult.SyncedToDownloadsFallback
        } else {
            ExportResult.Failed
        }
    }

    @RequiresApi(Build.VERSION_CODES.Q)
    private fun existsInMediaStoreQ(
        resolver: ContentResolver,
        collection: Uri,
        displayName: String,
        relativePath: String,
    ): Boolean {
        val projection = arrayOf(MediaStore.MediaColumns._ID)
        val selection =
            "${MediaStore.MediaColumns.DISPLAY_NAME} = ? AND " +
                "(${MediaStore.MediaColumns.RELATIVE_PATH} = ? OR ${MediaStore.MediaColumns.RELATIVE_PATH} = ?) AND " +
                "${MediaStore.MediaColumns.IS_PENDING} = 0"
        val args = arrayOf(displayName, relativePath, "$relativePath/")
        return runCatching {
            resolver.query(collection, projection, selection, args, null)?.use { cursor ->
                cursor.moveToFirst()
            } ?: false
        }.getOrDefault(false)
    }

    @RequiresApi(Build.VERSION_CODES.Q)
    private fun insertIntoMediaStoreQ(
        resolver: ContentResolver,
        collection: Uri,
        sourceFile: File,
        mimeType: String,
        relativePath: String,
        isImageCollection: Boolean,
    ): Boolean {
        val lastModMs = sourceFile.lastModified().takeIf { it > 0L } ?: System.currentTimeMillis()
        val lastModSec = lastModMs / 1000L
        val values = ContentValues().apply {
            put(MediaStore.MediaColumns.DISPLAY_NAME, sourceFile.name)
            put(MediaStore.MediaColumns.MIME_TYPE, mimeType)
            put(MediaStore.MediaColumns.RELATIVE_PATH, relativePath)
            put(MediaStore.MediaColumns.DATE_ADDED, lastModSec)
            put(MediaStore.MediaColumns.DATE_MODIFIED, lastModSec)
            if (isImageCollection) {
                put(MediaStore.Images.Media.DATE_TAKEN, lastModMs)
            }
            put(MediaStore.MediaColumns.IS_PENDING, 1)
        }
        val uri = runCatching { resolver.insert(collection, values) }.getOrNull() ?: return false
        return try {
            val out = resolver.openOutputStream(uri, "w") ?: error("openOutputStream returned null")
            out.use { dst ->
                sourceFile.inputStream().use { src ->
                    src.copyTo(dst)
                }
                dst.flush()
            }
            val publish = ContentValues().apply {
                put(MediaStore.MediaColumns.IS_PENDING, 0)
            }
            resolver.update(uri, publish, null, null)
            true
        } catch (t: Throwable) {
            runCatching { resolver.delete(uri, null, null) }
            Timber.w(t, "GallerySync: MediaStore write failed for %s (%s)", sourceFile.name, relativePath)
            false
        }
    }

    @Suppress("DEPRECATION")
    private fun exportLegacyPublicDir(
        context: Context,
        sourceFile: File,
        mimeType: String,
    ): ExportResult {
        val picturesDir = File(
            Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_PICTURES),
            ALBUM_DIR_NAME,
        )
        val picRes = copyToPublicDirAndScan(context, sourceFile, picturesDir, mimeType)
        if (picRes == ExportResult.AlreadySynced || picRes == ExportResult.SyncedToPictures) {
            return picRes
        }
        val downloadsDir = File(
            Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS),
            ALBUM_DIR_NAME,
        )
        return when (copyToPublicDirAndScan(context, sourceFile, downloadsDir, mimeType)) {
            ExportResult.AlreadySynced -> ExportResult.AlreadySynced
            ExportResult.SyncedToPictures -> ExportResult.SyncedToDownloadsFallback
            else -> ExportResult.Failed
        }
    }

    private fun copyToPublicDirAndScan(
        context: Context,
        sourceFile: File,
        targetDir: File,
        mimeType: String,
    ): ExportResult {
        return runCatching {
            if (!targetDir.exists() && !targetDir.mkdirs()) {
                return@runCatching ExportResult.Failed
            }
            val dest = File(targetDir, sourceFile.name)
            if (dest.isFile && dest.length() == sourceFile.length()) {
                return@runCatching ExportResult.AlreadySynced
            }
            val tmp = File(targetDir, ".${sourceFile.name}.tmp")
            try {
                sourceFile.inputStream().use { src ->
                    tmp.outputStream().use { dst ->
                        src.copyTo(dst)
                        dst.flush()
                    }
                }
                if (dest.exists()) dest.delete()
                if (!tmp.renameTo(dest)) {
                    sourceFile.copyTo(dest, overwrite = true)
                    tmp.delete()
                }
                val lastMod = sourceFile.lastModified()
                if (lastMod > 0L) dest.setLastModified(lastMod)
            } finally {
                if (tmp.exists()) tmp.delete()
            }
            MediaScannerConnection.scanFile(
                context,
                arrayOf(dest.absolutePath),
                arrayOf(mimeType),
                null,
            )
            ExportResult.SyncedToPictures
        }.getOrElse {
            Timber.w(it, "GallerySync: legacy public dir write failed for %s", targetDir.absolutePath)
            ExportResult.Failed
        }
    }

    /** 单测专用重置：注入测试协程作用域、调度器与导出桩 */
    internal fun resetForTest(
        testScope: CoroutineScope,
        testDispatcher: CoroutineDispatcher,
        testExporter: ((File) -> ExportResult)? = null,
    ) {
        consumerJob?.cancel()
        queue.close()
        queue = Channel(capacity = QUEUE_CAPACITY)
        syncedKeys.clear()
        retroSyncTriggered.set(false)
        appContext = null
        scope = testScope
        ioDispatcher = testDispatcher
        exporter = testExporter
        startConsumer()
    }
}
