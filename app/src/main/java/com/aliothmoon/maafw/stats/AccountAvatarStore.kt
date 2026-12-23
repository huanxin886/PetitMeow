package com.aliothmoon.maafw.stats

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.net.Uri
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import com.aliothmoon.maafw.util.orientByExif
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.nio.file.Files
import java.util.UUID
import kotlin.coroutines.cancellation.CancellationException
import kotlin.coroutines.coroutineContext
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.withContext
import timber.log.Timber

/** 相册选图暂存处理结果（供编辑弹窗预览，未提交前绝不覆盖正式 `avatar.png`）。 */
sealed interface StagedAvatarResult {
    data class Ready(val file: File) : StagedAvatarResult
    data object TooLarge : StagedAvatarResult
    data object InvalidImage : StagedAvatarResult
    data object IoError : StagedAvatarResult
}

/**
 * 账号自定义头像处理、原子落盘与内存缓存管理器：
 * - 暂存阶段（[stagePickedAvatar]）在 IO 线程有界读取原图（上限 12 MiB），探测尺寸并降采样至 <= 512px、
 *   按 EXIF 摆正、居中裁成正方形并无损缩放到 256×256 PNG，写入 `cacheDir/account_avatar_tmp/`；
 * - 提交阶段（[commitStagedAvatar]）经 [AtomicFileStore.writeStreamAtomic] 原子落盘至
 *   `account_stats/accounts/<acct_key>/avatar.png`，成功后清理暂存文件；
 * - 内存使用线程安全 LRU（上限 24 张）按 `$accountKey:$avatarFileName:$avatarToken` 缓存，
 *   支持按账号驱逐与全量清空，且不依赖 Android-only `LruCache` 以便纯 JVM 单测安全调用。
 */
object AccountAvatarStore {

    const val MAX_SOURCE_BYTES: Long = 12L * 1024L * 1024L
    const val MAX_DECODE_DIMENSION: Int = 16384
    const val MAX_DECODE_TARGET_PX: Int = 512
    const val AVATAR_OUTPUT_SIZE_PX: Int = 256
    /** 与全量备份单头像条目上限保持严格一致（2 MiB），确保本地提交的头像永不触发备份超限。 */
    const val MAX_COMMIT_AVATAR_BYTES: Long = 2L * 1024L * 1024L
    /** 已提交/恢复头像 PNG IHDR 允许的最大宽高，拦截构造极小体积超大尺寸的 PNG 解压炸弹。 */
    const val MAX_AVATAR_PNG_DIMENSION: Int = 4096
    const val PNG_IHDR_MIN_HEADER_BYTES: Int = 24
    const val MAX_MEMORY_CACHE_ENTRIES: Int = 24
    const val STAGED_TMP_DIR_NAME: String = "account_avatar_tmp"

    private const val IO_BUFFER_SIZE: Int = 16 * 1024
    private const val STALE_TMP_TTL_MS: Long = 60L * 60L * 1000L

    private val PNG_MAGIC = byteArrayOf(
        0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
    )
    private val PNG_IHDR_TYPE = byteArrayOf(0x49, 0x48, 0x44, 0x52)

    private val cacheLock = Any()
    private var cacheEpoch: Long = 0L
    private val memoryCache = object : LinkedHashMap<String, ImageBitmap>(MAX_MEMORY_CACHE_ENTRIES, 0.75f, true) {
        override fun removeEldestEntry(eldest: MutableMap.MutableEntry<String, ImageBitmap>?): Boolean =
            size > MAX_MEMORY_CACHE_ENTRIES
    }

    /** 构造与单调修订戳绑定的规范缓存键，覆盖同名 `avatar.png` 后可立即失效旧缓存。 */
    fun cacheKeyFor(accountKey: String, avatarFileName: String, avatarToken: Long): String =
        "$accountKey:$avatarFileName:$avatarToken"

    /** 仅查询内存缓存（零磁盘 I/O，供 Composable 首帧直接命中减少闪烁）。 */
    fun getCachedAvatarBitmap(cacheKey: String): ImageBitmap? {
        if (cacheKey.isEmpty()) return null
        return synchronized(cacheLock) { memoryCache[cacheKey] }
    }

    /** 驱逐指定账号的所有头像内存缓存条目，并递增纪元阻断在途旧解码结果回写。 */
    fun evictAccount(accountKey: String) {
        if (accountKey.isEmpty()) return
        val prefix = "$accountKey:"
        synchronized(cacheLock) {
            cacheEpoch += 1L
            val iter = memoryCache.entries.iterator()
            while (iter.hasNext()) {
                if (iter.next().key.startsWith(prefix)) {
                    iter.remove()
                }
            }
        }
    }

    /** 清空全部头像内存缓存并递增纪元（全量备份恢复或 `reload()` 后调用）。 */
    fun clearMemoryCache() {
        synchronized(cacheLock) {
            cacheEpoch += 1L
            memoryCache.clear()
        }
    }

    /**
     * 纯字节校验 PNG 签名与首块 IHDR 尺寸（零 Android 依赖）：
     * 要求长度 >= 24、[0..7] 符合 PNG 魔数、[12..15] 为 `IHDR`、大端宽高均在 `1..MAX_AVATAR_PNG_DIMENSION`。
     */
    fun hasValidPngIhdrBytes(bytes: ByteArray): Boolean {
        if (bytes.size < PNG_IHDR_MIN_HEADER_BYTES) return false
        for (i in PNG_MAGIC.indices) {
            if (bytes[i] != PNG_MAGIC[i]) return false
        }
        for (i in PNG_IHDR_TYPE.indices) {
            if (bytes[12 + i] != PNG_IHDR_TYPE[i]) return false
        }
        val width = readBigEndianInt(bytes, 16)
        val height = readBigEndianInt(bytes, 20)
        return width in 1..MAX_AVATAR_PNG_DIMENSION && height in 1..MAX_AVATAR_PNG_DIMENSION
    }

    /** 计算 2 的幂次降采样倍率，保证解码后最长边不超过 [maxEdge]。 */
    internal fun computeInSampleSize(
        width: Int,
        height: Int,
        maxEdge: Int = MAX_DECODE_TARGET_PX,
    ): Int {
        if (width <= 0 || height <= 0 || maxEdge <= 0) return 1
        var sample = 1
        val maxDim = maxOf(width, height)
        while (maxDim / sample > maxEdge) {
            sample *= 2
        }
        return sample
    }

    /**
     * 在 IO 线程安全读取相册图片并生成 `256×256` 居中正方形 PNG 暂存文件。
     * 取消或失败时自动清理所有中间文件与位图，不触碰正式账号头像文件。
     */
    suspend fun stagePickedAvatar(context: Context, uri: Uri): StagedAvatarResult = withContext(Dispatchers.IO) {
        val appContext = context.applicationContext ?: context
        val tmpDir = File(appContext.cacheDir, STAGED_TMP_DIR_NAME)
        if (!tmpDir.exists() && !tmpDir.mkdirs() && !tmpDir.isDirectory) {
            Timber.w("Failed to create staged avatar temp directory: %s", tmpDir.absolutePath)
            return@withContext StagedAvatarResult.IoError
        }
        cleanupStaleTempFiles(tmpDir)

        val token = UUID.randomUUID().toString()
        val rawTmp = File(tmpDir, "staged_$token.tmp")
        val stagedPng = File(tmpDir, "staged_$token.png")
        try {
            val copyStatus = copyBoundedFromUri(appContext, uri, rawTmp)
            if (copyStatus != CopyStatus.OK) {
                return@withContext when (copyStatus) {
                    CopyStatus.TOO_LARGE -> StagedAvatarResult.TooLarge
                    CopyStatus.EMPTY_OR_UNREADABLE -> StagedAvatarResult.InvalidImage
                    CopyStatus.IO_ERROR -> StagedAvatarResult.IoError
                    CopyStatus.OK -> StagedAvatarResult.IoError
                }
            }
            coroutineContext.ensureActive()

            val boundsOpts = BitmapFactory.Options().apply { inJustDecodeBounds = true }
            BitmapFactory.decodeFile(rawTmp.absolutePath, boundsOpts)
            val srcW = boundsOpts.outWidth
            val srcH = boundsOpts.outHeight
            if (srcW <= 0 || srcH <= 0 || srcW > MAX_DECODE_DIMENSION || srcH > MAX_DECODE_DIMENSION) {
                Timber.w("Rejected picked avatar with invalid bounds: %dx%d", srcW, srcH)
                return@withContext StagedAvatarResult.InvalidImage
            }

            val sampleSize = computeInSampleSize(srcW, srcH, MAX_DECODE_TARGET_PX)
            val decodeOpts = BitmapFactory.Options().apply {
                inSampleSize = sampleSize
                inPreferredConfig = Bitmap.Config.ARGB_8888
            }
            val decoded = BitmapFactory.decodeFile(rawTmp.absolutePath, decodeOpts)
                ?: return@withContext StagedAvatarResult.InvalidImage

            val oriented = try {
                orientByExif(rawTmp.absolutePath, decoded)
            } catch (e: Exception) {
                decoded.recycle()
                if (e is CancellationException) throw e
                Timber.w(e, "Failed to orient picked avatar by EXIF")
                return@withContext StagedAvatarResult.InvalidImage
            }

            val cropped = try {
                cropCenterSquare(oriented)
            } catch (e: Exception) {
                oriented.recycle()
                if (e is CancellationException) throw e
                Timber.w(e, "Failed to center-crop picked avatar")
                return@withContext StagedAvatarResult.InvalidImage
            }
            if (cropped == null) {
                return@withContext StagedAvatarResult.InvalidImage
            }

            val scaled = try {
                scaleToSquare(cropped, AVATAR_OUTPUT_SIZE_PX)
            } catch (e: Exception) {
                cropped.recycle()
                if (e is CancellationException) throw e
                Timber.w(e, "Failed to scale picked avatar to %dpx", AVATAR_OUTPUT_SIZE_PX)
                return@withContext StagedAvatarResult.IoError
            }

            val compressed = try {
                coroutineContext.ensureActive()
                FileOutputStream(stagedPng).use { fos ->
                    scaled.compress(Bitmap.CompressFormat.PNG, 100, fos) && run {
                        fos.flush()
                        true
                    }
                }
            } finally {
                scaled.recycle()
            }

            if (!compressed || !stagedPng.isFile || stagedPng.length() <= 0L) {
                deleteStagedAvatar(stagedPng)
                return@withContext StagedAvatarResult.IoError
            }
            StagedAvatarResult.Ready(stagedPng)
        } catch (e: CancellationException) {
            deleteStagedAvatar(stagedPng)
            throw e
        } catch (e: OutOfMemoryError) {
            deleteStagedAvatar(stagedPng)
            Timber.e(e, "Out of memory while staging picked avatar")
            StagedAvatarResult.InvalidImage
        } catch (e: Exception) {
            deleteStagedAvatar(stagedPng)
            Timber.w(e, "Unexpected failure while staging picked avatar")
            StagedAvatarResult.IoError
        } finally {
            runCatching { if (rawTmp.exists()) rawTmp.delete() }
        }
    }

    /** 将暂存 `256×256` PNG 原子写入目标 `avatar.png`，成功后清理暂存文件。 */
    fun commitStagedAvatar(stagedFile: File, destFile: File): Boolean {
        if (!writeStagedAvatarToDest(stagedFile, destFile)) return false
        deleteStagedAvatar(stagedFile)
        return true
    }

    /**
     * 带回滚保障的事务式头像提交：
     * - 覆写 [destFile] 前先快照其既有原始字节（读取既有文件失败时拒绝覆写，避免误删原图）；
     * - 原子写入 [destFile] 后执行 [commitProfile]；
     * - 仅当 [commitProfile] 返回 `true` 后才清理 [stagedFile]；
     * - 若 [commitProfile] 返回 `false` 或抛出异常，自动恢复原 [destFile]（原不存在则删除新建孤儿）并完整保留 [stagedFile] 供重试。
     */
    fun commitStagedAvatarTransactionally(
        stagedFile: File,
        destFile: File,
        commitProfile: () -> Boolean,
    ): Boolean {
        if (!isValidStagedAvatarFile(stagedFile)) return false
        val isDestSymlink = runCatching { Files.isSymbolicLink(destFile.toPath()) }.getOrDefault(false)
        if (isDestSymlink || destFile.isDirectory) {
            Timber.w("Refused transactional avatar commit to unsafe destination: %s", destFile.name)
            return false
        }
        val previousBytes: ByteArray? = if (destFile.exists()) {
            val prevLen = destFile.length()
            if (prevLen !in 1L..MAX_COMMIT_AVATAR_BYTES) {
                Timber.w("Refused transactional avatar commit due to unreadable/oversized existing destination: len=%d", prevLen)
                return false
            }
            runCatching { destFile.readBytes() }.onFailure { err ->
                Timber.w(err, "Failed to snapshot existing avatar before commit")
            }.getOrNull() ?: return false
        } else {
            null
        }

        if (!writeStagedAvatarToDest(stagedFile, destFile)) {
            return false
        }

        val profileCommitted = try {
            commitProfile()
        } catch (t: Throwable) {
            rollbackDestinationAvatar(destFile, previousBytes)
            throw t
        }
        if (profileCommitted) {
            deleteStagedAvatar(stagedFile)
            return true
        }
        rollbackDestinationAvatar(destFile, previousBytes)
        return false
    }

    /** 安全清理暂存头像文件。 */
    fun deleteStagedAvatar(file: File?) {
        if (file == null) return
        runCatching {
            if (file.isFile && !file.delete()) {
                Timber.w("Failed to delete staged avatar file: %s", file.name)
            }
        }.onFailure { err ->
            Timber.w(err, "Error while deleting staged avatar file: %s", file.name)
        }
    }

    /** 在 IO 线程加载并缓存已提交账号头像；若解码期间发生驱逐或清空，绝不回写陈旧结果。 */
    suspend fun loadAvatarBitmap(file: File, cacheKey: String): ImageBitmap? =
        loadAvatarBitmapInternal(file = file, cacheKey = cacheKey, decoder = ::decodeAvatarFile)

    internal suspend fun loadAvatarBitmapInternal(
        file: File,
        cacheKey: String,
        decoder: suspend (File) -> ImageBitmap?,
    ): ImageBitmap? {
        if (cacheKey.isNotEmpty()) {
            getCachedAvatarBitmap(cacheKey)?.let { return it }
        }
        return withContext(Dispatchers.IO) {
            val startEpoch = synchronized(cacheLock) {
                if (cacheKey.isNotEmpty()) {
                    memoryCache[cacheKey]?.let { return@withContext it }
                }
                cacheEpoch
            }
            val decoded = decoder(file) ?: return@withContext null
            if (cacheKey.isNotEmpty()) {
                synchronized(cacheLock) {
                    if (cacheEpoch == startEpoch) {
                        memoryCache[cacheKey] = decoded
                    }
                }
            }
            decoded
        }
    }

    /** 在 IO 线程解码编辑弹窗的暂存预览图（不写入主账号 LRU 缓存）。 */
    suspend fun loadStagedPreviewBitmap(file: File): ImageBitmap? = withContext(Dispatchers.IO) {
        decodeAvatarFile(file)
    }

    private fun isValidStagedAvatarFile(stagedFile: File): Boolean {
        val len = stagedFile.length()
        if (!stagedFile.isFile || len <= 0L || len > MAX_COMMIT_AVATAR_BYTES) {
            Timber.w("Refused invalid staged avatar file: exists=%s len=%d", stagedFile.isFile, len)
            return false
        }
        if (!hasValidPngHeaderAndDimensions(stagedFile)) {
            Timber.w("Refused staged avatar with invalid PNG header or IHDR bounds: %s", stagedFile.name)
            return false
        }
        return true
    }

    private fun writeStagedAvatarToDest(stagedFile: File, destFile: File): Boolean {
        if (!isValidStagedAvatarFile(stagedFile)) return false
        val writeResult = AtomicFileStore.writeStreamAtomic(
            target = destFile,
            maintainBackup = false,
            rejectSymlink = true,
        ) { output ->
            stagedFile.inputStream().use { input ->
                input.copyTo(output, IO_BUFFER_SIZE)
            }
            true
        }
        if (!writeResult.ok) {
            Timber.w(
                writeResult.cause,
                "Failed to commit staged avatar to %s [%s]: %s",
                destFile.name,
                writeResult.errorCode,
                writeResult.errorMessage,
            )
            return false
        }
        return true
    }

    private fun rollbackDestinationAvatar(destFile: File, previousBytes: ByteArray?) {
        if (previousBytes != null) {
            val res = AtomicFileStore.writeBytesAtomic(
                target = destFile,
                bytes = previousBytes,
                maintainBackup = false,
                rejectSymlink = true,
            )
            if (!res.ok) {
                Timber.e(res.cause, "Failed to rollback previous avatar bytes for %s", destFile.name)
            }
        } else {
            runCatching { AtomicFileStore.deleteWithBackup(destFile) }
                .onFailure { err -> Timber.e(err, "Failed to delete uncommitted avatar file %s", destFile.name) }
        }
    }

    private enum class CopyStatus {
        OK,
        TOO_LARGE,
        EMPTY_OR_UNREADABLE,
        IO_ERROR,
    }

    private suspend fun copyBoundedFromUri(
        context: Context,
        uri: Uri,
        target: File,
    ): CopyStatus {
        val stream = try {
            context.contentResolver.openInputStream(uri)
        } catch (e: Exception) {
            if (e is CancellationException) throw e
            Timber.w(e, "Unable to open input stream for picked avatar URI")
            return CopyStatus.EMPTY_OR_UNREADABLE
        } ?: return CopyStatus.EMPTY_OR_UNREADABLE

        return try {
            var totalBytes = 0L
            val buffer = ByteArray(IO_BUFFER_SIZE)
            stream.use { input ->
                FileOutputStream(target).use { output ->
                    while (true) {
                        coroutineContext.ensureActive()
                        val read = input.read(buffer)
                        if (read < 0) break
                        totalBytes += read.toLong()
                        if (totalBytes > MAX_SOURCE_BYTES) {
                            Timber.w("Picked avatar exceeded max source size (%d bytes)", MAX_SOURCE_BYTES)
                            return CopyStatus.TOO_LARGE
                        }
                        output.write(buffer, 0, read)
                    }
                    output.flush()
                }
            }
            if (totalBytes <= 0L) CopyStatus.EMPTY_OR_UNREADABLE else CopyStatus.OK
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.w(e, "Failed while reading picked avatar stream")
            CopyStatus.IO_ERROR
        }
    }

    private fun cropCenterSquare(source: Bitmap): Bitmap? {
        val side = minOf(source.width, source.height)
        if (side <= 0) {
            source.recycle()
            return null
        }
        if (source.width == source.height) return source
        val left = (source.width - side) / 2
        val top = (source.height - side) / 2
        val cropped = Bitmap.createBitmap(source, left, top, side, side)
        if (cropped !== source) {
            source.recycle()
        }
        return cropped
    }

    private fun scaleToSquare(source: Bitmap, targetSize: Int): Bitmap {
        if (source.width == targetSize && source.height == targetSize) return source
        val scaled = Bitmap.createScaledBitmap(source, targetSize, targetSize, true)
        if (scaled !== source) {
            source.recycle()
        }
        return scaled
    }

    private fun decodeAvatarFile(file: File): ImageBitmap? {
        val len = file.length()
        if (!file.isFile || len <= 0L || len > MAX_COMMIT_AVATAR_BYTES) return null
        return try {
            val boundsOpts = BitmapFactory.Options().apply { inJustDecodeBounds = true }
            BitmapFactory.decodeFile(file.absolutePath, boundsOpts)
            val width = boundsOpts.outWidth
            val height = boundsOpts.outHeight
            if (width <= 0 || height <= 0 || width > MAX_DECODE_DIMENSION || height > MAX_DECODE_DIMENSION) {
                Timber.w("Rejected avatar decode with invalid bounds %dx%d: %s", width, height, file.name)
                return null
            }
            val decodeOpts = BitmapFactory.Options().apply {
                inSampleSize = computeInSampleSize(width, height, MAX_DECODE_TARGET_PX)
                inPreferredConfig = Bitmap.Config.ARGB_8888
            }
            BitmapFactory.decodeFile(file.absolutePath, decodeOpts)?.asImageBitmap()
        } catch (e: OutOfMemoryError) {
            Timber.e(e, "Out of memory while decoding avatar file: %s", file.name)
            null
        } catch (e: Exception) {
            if (e is CancellationException) throw e
            Timber.w(e, "Failed to decode avatar file: %s", file.name)
            null
        }
    }

    private fun hasValidPngHeaderAndDimensions(file: File): Boolean = runCatching {
        FileInputStream(file).use { fis ->
            val header = ByteArray(PNG_IHDR_MIN_HEADER_BYTES)
            var offset = 0
            while (offset < header.size) {
                val n = fis.read(header, offset, header.size - offset)
                if (n < 0) return false
                offset += n
            }
            hasValidPngIhdrBytes(header)
        }
    }.getOrDefault(false)

    private fun readBigEndianInt(bytes: ByteArray, offset: Int): Int =
        ((bytes[offset].toInt() and 0xFF) shl 24) or
            ((bytes[offset + 1].toInt() and 0xFF) shl 16) or
            ((bytes[offset + 2].toInt() and 0xFF) shl 8) or
            (bytes[offset + 3].toInt() and 0xFF)

    private fun cleanupStaleTempFiles(tmpDir: File) {
        val cutoff = System.currentTimeMillis() - STALE_TMP_TTL_MS
        tmpDir.listFiles { f -> f.isFile && f.name.startsWith("staged_") }
            .orEmpty()
            .forEach { file ->
                if (file.lastModified() in 1L..cutoff) {
                    runCatching { file.delete() }
                }
            }
    }
}
