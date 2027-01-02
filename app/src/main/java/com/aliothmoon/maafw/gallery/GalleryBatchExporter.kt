package com.aliothmoon.maafw.gallery

import android.content.Context
import android.net.Uri
import android.provider.DocumentsContract
import com.aliothmoon.maafw.stats.AccountScopedStats
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.util.Locale
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import timber.log.Timber

/** 单条待批量导出的相册条目（兼容焕彩截图、奇迹盛宴截图与全岛高清拼图 PNG）。 */
data class GalleryExportEntry(
    val id: String,
    val sourceFile: File,
    val exportFileName: String,
    val mimeType: String,
    val accountSubfolder: String? = null,
) {
    companion object {
        fun fromScreenshot(
            item: LocalScreenshotItem,
            accountSubfolder: String? = null,
        ): GalleryExportEntry = GalleryExportEntry(
            id = item.canonicalPath,
            sourceFile = item.file,
            exportFileName = sanitizeExportFileName(item.fileName),
            mimeType = mimeTypeForFileName(item.fileName),
            accountSubfolder = accountSubfolder,
        )

        /** 全岛拼图仅导出独立命名的 PNG 文件，清单留在本机原目录（对齐 PR #1896）。 */
        fun fromHdStitch(
            item: HdStitchItem,
            accountSubfolder: String? = null,
        ): GalleryExportEntry = GalleryExportEntry(
            id = item.canonicalPath,
            sourceFile = item.imageFile,
            exportFileName = sanitizeExportFileName(item.exportFileName),
            mimeType = "image/png",
            accountSubfolder = accountSubfolder,
        )
    }
}

/** 批量导出配置。 */
data class GalleryBatchExportOptions(
    /** 增量导出：目标目录已存在同名文件时直接跳过，避免重复写入。 */
    val incrementalSkipExisting: Boolean = true,
    /** 可选按脱敏账号目录分组导出（绝不写入明文 UID）。 */
    val groupByAccountSubfolder: Boolean = false,
)

/** 导出进度快照。 */
data class GalleryExportProgress(
    val processed: Int,
    val total: Int,
    val exported: Int,
    val skipped: Int,
    val failed: Int,
    val currentFileName: String = "",
)

/** 批量导出最终统计结果。 */
data class GalleryBatchExportResult(
    val total: Int = 0,
    val exported: Int = 0,
    val skipped: Int = 0,
    val failed: Int = 0,
    val cancelled: Boolean = false,
    val errors: List<String> = emptyList(),
)

/** 多选 / 反选 / 清空纯状态操作工具（供 UI 与单元测试复用）。 */
object GallerySelectionHelper {
    fun selectAll(visibleIds: Collection<String>): Set<String> = LinkedHashSet(visibleIds)

    fun invertSelection(currentSelected: Set<String>, visibleIds: Collection<String>): Set<String> {
        val visibleSet = LinkedHashSet(visibleIds)
        val result = LinkedHashSet<String>()
        for (id in currentSelected) {
            if (id !in visibleSet) result.add(id)
        }
        for (id in visibleSet) {
            if (id !in currentSelected) result.add(id)
        }
        return result
    }

    fun toggleSelection(currentSelected: Set<String>, id: String): Set<String> {
        val next = LinkedHashSet(currentSelected)
        if (!next.add(id)) {
            next.remove(id)
        }
        return next
    }

    fun pruneSelection(currentSelected: Set<String>, existingIds: Set<String>): Set<String> =
        currentSelected.filterTo(LinkedHashSet()) { it in existingIds }

    fun clearSelection(): Set<String> = emptySet()
}

/** 抽象导出目标目录树，支持 SAF `DocumentsContract` 与纯 JVM 文件目录单测。 */
interface GalleryExportDestination {
    /** 列出指定子目录（null 表示根目录）内已存在的文件名集合（用于增量跳过）。 */
    fun listExistingFileNames(subfolder: String?): Set<String>

    /** 将输入流写入目标目录（可选子目录）下的指定文件名。 */
    fun writeFile(subfolder: String?, fileName: String, mimeType: String, source: InputStream)
}

/** 基于普通本地目录的实现（支持原子临时文件替换与纯 JVM 单元测试）。 */
class DirectoryExportDestination(
    private val rootDir: File,
) : GalleryExportDestination {

    override fun listExistingFileNames(subfolder: String?): Set<String> {
        val dir = resolveTargetDir(subfolder, createIfMissing = false) ?: return emptySet()
        if (!dir.isDirectory) return emptySet()
        return dir.listFiles()
            .orEmpty()
            .filter { it.isFile }
            .mapTo(LinkedHashSet()) { it.name }
    }

    override fun writeFile(
        subfolder: String?,
        fileName: String,
        mimeType: String,
        source: InputStream,
    ) {
        val dir = resolveTargetDir(subfolder, createIfMissing = true)
            ?: throw IOException("Failed to prepare export target directory")
        val safeName = sanitizeExportFileName(fileName)
        val target = File(dir, safeName)
        val canonicalDir = dir.canonicalFile
        val canonicalTarget = target.canonicalFile
        if (!LocalScreenshotGalleryRepository.isStrictlyWithinDirectory(canonicalTarget, canonicalDir)) {
            throw SecurityException("Refused export file path outside target directory")
        }
        val tmp = File(canonicalDir, ".${safeName}.${System.nanoTime()}.tmp")
        try {
            tmp.outputStream().use { out ->
                source.copyTo(out, DEFAULT_COPY_BUFFER_BYTES)
                out.flush()
            }
            if (canonicalTarget.exists() && !canonicalTarget.delete()) {
                throw IOException("Failed to overwrite existing target file: $safeName")
            }
            if (!tmp.renameTo(canonicalTarget)) {
                tmp.copyTo(canonicalTarget, overwrite = true)
                tmp.delete()
            }
        } catch (err: Exception) {
            tmp.delete()
            throw err
        }
    }

    private fun resolveTargetDir(subfolder: String?, createIfMissing: Boolean): File? {
        val canonicalRoot = rootDir.canonicalFile
        if (createIfMissing && !canonicalRoot.exists() && !canonicalRoot.mkdirs()) {
            return null
        }
        val cleanSub = subfolder?.trim()?.takeIf(String::isNotEmpty) ?: return canonicalRoot
        if (!isSafeSubfolderSegment(cleanSub)) {
            throw SecurityException("Refused unsafe account export subfolder")
        }
        val subDir = File(canonicalRoot, cleanSub)
        if (createIfMissing && !subDir.exists() && !subDir.mkdirs()) {
            return null
        }
        val canonicalSub = subDir.canonicalFile
        if (!LocalScreenshotGalleryRepository.isStrictlyWithinDirectory(canonicalSub, canonicalRoot)) {
            throw SecurityException("Refused escaped export subfolder")
        }
        return canonicalSub
    }
}

/**
 * 基于 Android SAF `DocumentsContract` 的目标目录树导出器（零额外 `DocumentFile` 依赖）。
 * - 缓存各子目录已有文件名以实现 O(1) 增量跳过；
 * - 写入失败或取消时自动清理半成品文档。
 */
class SafTreeExportDestination(
    private val context: Context,
    private val treeUri: Uri,
) : GalleryExportDestination {

    private val resolver = context.contentResolver
    private val rootDocId: String = DocumentsContract.getTreeDocumentId(treeUri)
    private val folderDocIdCache = LinkedHashMap<String, String>()

    override fun listExistingFileNames(subfolder: String?): Set<String> {
        val parentDocId = resolveFolderDocId(subfolder, createIfMissing = false) ?: return emptySet()
        val childrenUri = DocumentsContract.buildChildDocumentsUriUsingTree(treeUri, parentDocId)
        val projection = arrayOf(
            DocumentsContract.Document.COLUMN_DISPLAY_NAME,
            DocumentsContract.Document.COLUMN_MIME_TYPE,
        )
        val names = LinkedHashSet<String>()
        resolver.query(childrenUri, projection, null, null, null)?.use { cursor ->
            val nameIdx = cursor.getColumnIndex(DocumentsContract.Document.COLUMN_DISPLAY_NAME)
            val mimeIdx = cursor.getColumnIndex(DocumentsContract.Document.COLUMN_MIME_TYPE)
            while (cursor.moveToNext()) {
                val mime = if (mimeIdx >= 0) cursor.getString(mimeIdx) else null
                if (mime == DocumentsContract.Document.MIME_TYPE_DIR) continue
                val name = if (nameIdx >= 0) cursor.getString(nameIdx) else null
                if (!name.isNullOrBlank()) names.add(name)
            }
        }
        return names
    }

    override fun writeFile(
        subfolder: String?,
        fileName: String,
        mimeType: String,
        source: InputStream,
    ) {
        val parentDocId = resolveFolderDocId(subfolder, createIfMissing = true)
            ?: throw IOException("Unable to access or create SAF export subfolder")
        val parentUri = DocumentsContract.buildDocumentUriUsingTree(treeUri, parentDocId)
        val safeName = sanitizeExportFileName(fileName)
        val createdUri = DocumentsContract.createDocument(resolver, parentUri, mimeType, safeName)
            ?: throw IOException("Failed to create SAF document for $safeName")
        try {
            val out = resolver.openOutputStream(createdUri, "w")
                ?: throw IOException("Failed to open SAF output stream for $safeName")
            out.use { stream ->
                source.copyTo(stream, DEFAULT_COPY_BUFFER_BYTES)
                stream.flush()
            }
        } catch (err: Exception) {
            runCatching { DocumentsContract.deleteDocument(resolver, createdUri) }
            throw err
        }
    }

    private fun resolveFolderDocId(subfolder: String?, createIfMissing: Boolean): String? {
        val cleanSub = subfolder?.trim()?.takeIf(String::isNotEmpty) ?: return rootDocId
        if (!isSafeSubfolderSegment(cleanSub)) {
            throw SecurityException("Refused unsafe SAF subfolder name")
        }
        folderDocIdCache[cleanSub]?.let { return it }

        val childrenUri = DocumentsContract.buildChildDocumentsUriUsingTree(treeUri, rootDocId)
        val projection = arrayOf(
            DocumentsContract.Document.COLUMN_DOCUMENT_ID,
            DocumentsContract.Document.COLUMN_DISPLAY_NAME,
            DocumentsContract.Document.COLUMN_MIME_TYPE,
        )
        resolver.query(childrenUri, projection, null, null, null)?.use { cursor ->
            val idIdx = cursor.getColumnIndex(DocumentsContract.Document.COLUMN_DOCUMENT_ID)
            val nameIdx = cursor.getColumnIndex(DocumentsContract.Document.COLUMN_DISPLAY_NAME)
            val mimeIdx = cursor.getColumnIndex(DocumentsContract.Document.COLUMN_MIME_TYPE)
            while (cursor.moveToNext()) {
                val mime = if (mimeIdx >= 0) cursor.getString(mimeIdx) else null
                val name = if (nameIdx >= 0) cursor.getString(nameIdx) else null
                val docId = if (idIdx >= 0) cursor.getString(idIdx) else null
                if (mime == DocumentsContract.Document.MIME_TYPE_DIR &&
                    name != null &&
                    name.equals(cleanSub, ignoreCase = true) &&
                    !docId.isNullOrBlank()
                ) {
                    folderDocIdCache[cleanSub] = docId
                    return docId
                }
            }
        }
        if (!createIfMissing) return null

        val rootUri = DocumentsContract.buildDocumentUriUsingTree(treeUri, rootDocId)
        val created = DocumentsContract.createDocument(
            resolver,
            rootUri,
            DocumentsContract.Document.MIME_TYPE_DIR,
            cleanSub,
        ) ?: return null
        val newId = DocumentsContract.getDocumentId(created)
        folderDocIdCache[cleanSub] = newId
        return newId
    }
}

/**
 * 相册批量增量导出引擎：
 * - 逐项经安全边界校验器复核源文件后才读取；
 * - 增量模式下按目标子目录已存在文件名集合（大小写不敏感，兼容 FAT/exFAT/SAF）跳过同名文件；
 * - 响应协程取消且严禁吞掉 [CancellationException]。
 */
object GalleryBatchExporter {

    suspend fun exportBatch(
        entries: List<GalleryExportEntry>,
        destination: GalleryExportDestination,
        validator: (File) -> Result<File>,
        options: GalleryBatchExportOptions = GalleryBatchExportOptions(),
        onProgress: (GalleryExportProgress) -> Unit = {},
    ): GalleryBatchExportResult {
        if (entries.isEmpty()) return GalleryBatchExportResult()

        val existingByFolder = LinkedHashMap<String?, MutableSet<String>>()
        val errors = ArrayList<String>()
        var exported = 0
        var skipped = 0
        var failed = 0
        var processed = 0

        for (entry in entries) {
            currentCoroutineContext().ensureActive()
            val targetSubfolder = if (options.groupByAccountSubfolder) {
                entry.accountSubfolder?.trim()?.takeIf(::isSafeSubfolderSegment)
            } else {
                null
            }
            val safeFileName = sanitizeExportFileName(entry.exportFileName)
            val normalizedKey = safeFileName.lowercase(Locale.ROOT)

            onProgress(
                GalleryExportProgress(
                    processed = processed,
                    total = entries.size,
                    exported = exported,
                    skipped = skipped,
                    failed = failed,
                    currentFileName = safeFileName,
                ),
            )

            val existingSet = existingByFolder.getOrPut(targetSubfolder) {
                runCatching {
                    destination.listExistingFileNames(targetSubfolder)
                        .mapTo(LinkedHashSet()) { it.lowercase(Locale.ROOT) }
                }.getOrElse { err ->
                    if (err is CancellationException) throw err
                    Timber.w(err, "GalleryBatchExporter failed to scan existing names in target folder")
                    LinkedHashSet()
                }
            }

            if (options.incrementalSkipExisting && normalizedKey in existingSet) {
                skipped += 1
                processed += 1
                continue
            }

            val validatedFile = validator(entry.sourceFile).getOrElse { err ->
                failed += 1
                processed += 1
                errors.add("$safeFileName: ${err.message ?: "validation failed"}")
                continue
            }

            try {
                validatedFile.inputStream().use { input ->
                    destination.writeFile(
                        subfolder = targetSubfolder,
                        fileName = safeFileName,
                        mimeType = entry.mimeType,
                        source = input,
                    )
                }
                existingSet.add(normalizedKey)
                exported += 1
            } catch (err: Exception) {
                if (err is CancellationException) throw err
                Timber.w(err, "GalleryBatchExporter failed to export %s", safeFileName)
                failed += 1
                errors.add("$safeFileName: ${err.message ?: "io error"}")
            }
            processed += 1
        }

        onProgress(
            GalleryExportProgress(
                processed = processed,
                total = entries.size,
                exported = exported,
                skipped = skipped,
                failed = failed,
            ),
        )

        return GalleryBatchExportResult(
            total = entries.size,
            exported = exported,
            skipped = skipped,
            failed = failed,
            cancelled = false,
            errors = errors,
        )
    }

    /**
     * 生成脱敏后的账号分组目录名（零明文 UID）：
     * - 仅接受已哈希 `acct_<16hex>` 或 `default` / `unrecognized`；
     * - 若传入别名，剥离危险字符并阻断 9 位纯数字 UID 形态，避免用户误将明文 UID 导出为目录名。
     */
    fun sanitizeAccountSubfolderName(
        accountKey: String?,
        accountAlias: String? = null,
        slotNumber: Int? = null,
    ): String {
        val rawKey = accountKey?.trim().orEmpty()
        if (rawKey.isEmpty() || rawKey == AccountScopedStats.DEFAULT_ACCOUNT_KEY) {
            return AccountScopedStats.DEFAULT_ACCOUNT_KEY
        }
        if (rawKey == AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY) {
            return AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY
        }
        if (!AccountScopedStats.isValidAccountKey(rawKey)) {
            return AccountScopedStats.DEFAULT_ACCOUNT_KEY
        }
        val shortTag = rawKey.take(13) // "acct_" + 8 hex chars
        val cleanAlias = accountAlias
            ?.trim()
            ?.replace(RAW_UID_DIGITS_REGEX, "id")
            ?.replace(UNSAFE_DIR_CHAR_REGEX, "_")
            ?.trim('_', '.', ' ')
            ?.take(20)
            .orEmpty()
        return when {
            cleanAlias.isNotEmpty() && isSafeSubfolderSegment("${cleanAlias}_$shortTag") -> "${cleanAlias}_$shortTag"
            slotNumber != null && slotNumber > 0 -> "account_${slotNumber}_$shortTag"
            else -> shortTag
        }
    }
}

private const val DEFAULT_COPY_BUFFER_BYTES = 32 * 1024
private val UNSAFE_DIR_CHAR_REGEX = Regex("""[/\\:*?"<>|\p{Cntrl}\s]+""")
// 用数字负向环视替代 \b，防止下划线或字母紧贴 9 位 UID 时（如 MyUID_123456789）绕过脱敏。
private val RAW_UID_DIGITS_REGEX = Regex("""(?<!\d)\d{9}(?!\d)""")
private val SAFE_SUBFOLDER_REGEX = Regex("""^[A-Za-z0-9_\-\u4e00-\u9fff]{1,48}$""")

internal fun isSafeSubfolderSegment(name: String): Boolean =
    name.isNotEmpty() &&
        name != "." &&
        name != ".." &&
        !name.contains("..") &&
        !name.contains('/') &&
        !name.contains('\\') &&
        SAFE_SUBFOLDER_REGEX.matches(name)

internal fun sanitizeExportFileName(raw: String): String {
    val base = File(raw).name
        .replace(Regex("""[/\\:*?"<>|\p{Cntrl}]"""), "_")
        .trim('.', ' ')
    return if (base.isEmpty()) "export.png" else base.take(140)
}

internal fun mimeTypeForFileName(fileName: String): String = when (
    fileName.substringAfterLast('.', "").lowercase(Locale.ROOT)
) {
    "jpg", "jpeg" -> "image/jpeg"
    "webp" -> "image/webp"
    else -> "image/png"
}
