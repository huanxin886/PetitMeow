package com.aliothmoon.maafw.config.backup

import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.nio.charset.StandardCharsets
import java.nio.file.Files
import java.util.Locale
import java.util.zip.ZipEntry
import java.util.zip.ZipInputStream
import java.util.zip.ZipOutputStream
import kotlin.coroutines.cancellation.CancellationException
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.JsonObject
import timber.log.Timber

/**
 * 可选全量用户数据扩展包：覆盖钓鱼/收获/图鉴/拾取/每日待办/居民图鉴账本、
 * 杂交种花工作台状态、自定义动作序列、实机校准 Profile、抛竿校准与岛屿用户覆盖。
 *
 * 新增字段均带空默认值，保持与不含新段的旧版备份 JSON/ZIP 100% 向后兼容。
 * 安全红线：严禁采集或写回 `account_salt.bin`、明文 UID、解锁手势、Keystore/Secret SharedPrefs 或任何日志缓存。
 */
@Serializable
data class FullDataBackupBundle(
    val schemaVersion: Int = 1,
    /** 统计与多账号账本 JSON（相对 `StorageLayout.externalRoot` 的白名单路径 -> UTF-8 文本）。 */
    val statsFiles: Map<String, String> = emptyMap(),
    /** 实机校准 Profile（`pi/overrides/profiles/<name>.json`）与抛竿校准（`pi/overrides/cast_calibration.json`）。 */
    val calibrationFiles: Map<String, String> = emptyMap(),
    /** 岛屿用户覆写（`pi/cache/islands/<island_id>/user_overrides.json`）。 */
    val islandOverrideFiles: Map<String, String> = emptyMap(),
    /** 内部私有目录白名单用户数据（`flower_workbench_state.json`，相对 `StorageLayout.internalFilesDir`）。 */
    val internalUserFiles: Map<String, String> = emptyMap(),
    /** 自定义动作序列 JSON（相对 `StorageLayout.externalRoot`：`custom_sequences/<name>.json`）。 */
    val customSequenceFiles: Map<String, String> = emptyMap(),
) {
    val totalFileCount: Int
        get() = statsFiles.size +
            calibrationFiles.size +
            islandOverrideFiles.size +
            internalUserFiles.size +
            customSequenceFiles.size
}

/** 单个文件恢复前的原始字节快照（含主文件与原 `.bak` 镜像），保证回滚不污染原有 `.bak`。 */
internal data class RestoredFileSnapshot(
    val file: File,
    val previousBytes: ByteArray?,
    val previousBackupBytes: ByteArray?,
)

/** 全量数据恢复事务句柄：保存主文件与 `.bak` 原始字节快照，确保回滚无损复原且绝不污染 `.bak`。 */
internal class FullDataRestoreTransaction(
    private val previousSnapshots: List<RestoredFileSnapshot>,
) {
    fun rollback() {
        for (snapshot in previousSnapshots.asReversed()) {
            val file = snapshot.file
            val previousBytes = snapshot.previousBytes
            if (previousBytes == null) {
                runCatching { AtomicFileStore.deleteWithBackup(file) }
                    .onFailure { Timber.e(it, "Failed to delete newly restored file during rollback: %s", file.path) }
            } else {
                // 回滚主文件禁用 maintainBackup，防止将已撤销的失败新载荷写入 .bak 造成镜像污染
                val res = AtomicFileStore.writeBytesAtomic(
                    target = file,
                    bytes = previousBytes,
                    maintainBackup = false,
                    rejectSymlink = true,
                )
                if (!res.ok) {
                    Timber.e(res.cause, "Failed to restore previous bytes during rollback: %s", file.path)
                }
                val backupFile = AtomicFileStore.backupFileFor(file)
                val prevBak = snapshot.previousBackupBytes
                if (prevBak != null) {
                    val bakRes = AtomicFileStore.writeBytesAtomic(
                        target = backupFile,
                        bytes = prevBak,
                        maintainBackup = false,
                        rejectSymlink = true,
                    )
                    if (!bakRes.ok) {
                        Timber.e(bakRes.cause, "Failed to restore previous .bak bytes during rollback: %s", backupFile.path)
                    }
                } else if (backupFile.exists()) {
                    runCatching {
                        if (!Files.isSymbolicLink(backupFile.toPath())) backupFile.delete()
                    }.onFailure {
                        Timber.w(it, "Failed to clean newly created .bak during rollback: %s", backupFile.path)
                    }
                }
            }
        }
    }
}

/**
 * 一键全量备份采集器、白名单事务恢复器与安全 ZIP 封包/解包器。
 */
internal object FullDataBackupHelper {

    private val validationJson = AppJson.Strict
    private val bundleJson = AppJson.Pretty

    private val SAFE_ACCOUNT_KEY_REGEX = Regex("^acct_[0-9a-f]{16}$")
    private val SAFE_PROFILE_NAME_REGEX = Regex("^[A-Za-z0-9._-]{1,64}\\.json$")
    private val SAFE_CUSTOM_SEQUENCE_NAME_REGEX = Regex("^[A-Za-z0-9._-]{1,64}\\.json$")
    private val SAFE_ISLAND_ID_REGEX = Regex("^[A-Za-z0-9_-]{1,64}$")

    internal const val FLOWER_WORKBENCH_REL_PATH = "flower_workbench_state.json"
    internal const val ZIP_BUNDLE_ENTRY = "full_data_bundle.json"
    internal const val ZIP_INTERNAL_PREFIX = "internal/"
    private const val MAX_ZIP_ENTRIES = 512
    private const val MAX_ZIP_TOTAL_BYTES = 16 * 1024 * 1024

    private val STATIC_STATS_REL_PATHS = listOf(
        "fishing_stats/ledger.json",
        "harvest_stats/harvest_ledger.json",
        "account_stats/account_index.json",
        "account_stats/hourly_stats.json",
        "account_stats/album_default/album_progress.json",
        "account_stats/daily_todo_default/daily_todo.json",
        "account_stats/neighbors_default/settled_neighbors.json",
        "account_stats/pickup_default/pickup_ledger.json",
    )

    private val ACCOUNT_SUB_FILES = listOf(
        "fishing/ledger.json",
        "harvest/harvest_ledger.json",
        "album/album_progress.json",
        "daily_todo/daily_todo.json",
        "neighbors/settled_neighbors.json",
        "pickup/pickup_ledger.json",
        "hourly_stats.json",
    )

    private val STATIC_INTERNAL_USER_REL_PATHS = listOf(
        FLOWER_WORKBENCH_REL_PATH,
    )

    private const val CAST_CALIBRATION_REL = "pi/overrides/cast_calibration.json"
    private const val PROFILES_PREFIX = "pi/overrides/profiles/"
    private const val ISLANDS_PREFIX = "pi/cache/islands/"
    private const val ISLAND_OVERRIDES_NAME = "user_overrides.json"
    private const val CUSTOM_SEQUENCES_PREFIX = "custom_sequences/"

    /** 敏感/凭据/日志路径硬拦截标记：精准覆盖凭据与本地机密，避免误杀用户合法序列命名（如 my_secret_route.json）。 */
    private val SENSITIVE_PATH_TOKENS = listOf(
        "account_salt.bin",
        "unlock/",
        "gesture.json",
        "shared_prefs",
        "keystore",
        "datastore/",
        "secrets/",
        "secret_store",
    )

    /** 拦截各类 Bot/推送密文文件（如 petit_wechat_secrets.xml / petit_telegram_secrets.* / *_secrets.json）。 */
    private val SENSITIVE_SECRET_FILE_REGEX = Regex("(^|/)(?:petit_[a-z0-9_]+_secrets(?:\\.[^/]+)?|[^/]*_secrets\\.(?:xml|json))$")

    private val SENSITIVE_EXTENSIONS = listOf(
        ".xml",
        ".log",
        ".db",
        ".db-wal",
        ".db-shm",
        ".bin",
        ".jks",
        ".p12",
        ".pem",
        ".key",
    )

    fun collect(layout: StorageLayout): FullDataBackupBundle {
        val extRootCanon = layout.externalRoot.canonicalFile
        val statsMap = LinkedHashMap<String, String>()
        for (rel in STATIC_STATS_REL_PATHS) {
            readFileIfRegularText(extRootCanon, File(layout.externalRoot, rel))?.let { statsMap[rel] = it }
        }
        val accountsDir = layout.accountsDir
        if (accountsDir.isDirectory && isContainedNonSymlink(extRootCanon, accountsDir)) {
            accountsDir.listFiles { f -> f.isDirectory && SAFE_ACCOUNT_KEY_REGEX.matches(f.name) }
                .orEmpty()
                .sortedBy { it.name }
                .forEach { accountDir ->
                    if (!isContainedNonSymlink(extRootCanon, accountDir)) return@forEach
                    for (sub in ACCOUNT_SUB_FILES) {
                        val rel = "account_stats/accounts/${accountDir.name}/$sub"
                        readFileIfRegularText(extRootCanon, File(accountDir, sub))?.let { statsMap[rel] = it }
                    }
                }
        }

        val calibMap = LinkedHashMap<String, String>()
        readFileIfRegularText(extRootCanon, layout.castCalibrationFile)?.let { calibMap[CAST_CALIBRATION_REL] = it }
        val profilesDir = layout.calibrationProfilesDir
        if (profilesDir.isDirectory && isContainedNonSymlink(extRootCanon, profilesDir)) {
            profilesDir.listFiles { f -> f.isFile && SAFE_PROFILE_NAME_REGEX.matches(f.name) }
                .orEmpty()
                .sortedBy { it.name }
                .forEach { file ->
                    readFileIfRegularText(extRootCanon, file)?.let { calibMap["$PROFILES_PREFIX${file.name}"] = it }
                }
        }

        val islandMap = LinkedHashMap<String, String>()
        val islandsDir = layout.islandsCacheDir
        if (islandsDir.isDirectory && isContainedNonSymlink(extRootCanon, islandsDir)) {
            islandsDir.listFiles { f -> f.isDirectory && SAFE_ISLAND_ID_REGEX.matches(f.name) }
                .orEmpty()
                .sortedBy { it.name }
                .forEach { islandDir ->
                    if (!isContainedNonSymlink(extRootCanon, islandDir)) return@forEach
                    val overrideFile = File(islandDir, ISLAND_OVERRIDES_NAME)
                    readFileIfRegularText(extRootCanon, overrideFile)?.let {
                        islandMap["$ISLANDS_PREFIX${islandDir.name}/$ISLAND_OVERRIDES_NAME"] = it
                    }
                }
        }

        val internalMap = LinkedHashMap<String, String>()
        val internalDir = layout.internalFilesDir
        if (internalDir != null && internalDir.isDirectory && !isSymlinkSafe(internalDir)) {
            val internalRootCanon = internalDir.canonicalFile
            for (rel in STATIC_INTERNAL_USER_REL_PATHS) {
                readFileIfRegularText(internalRootCanon, File(internalDir, rel))?.let { internalMap[rel] = it }
            }
        }

        val customSeqMap = LinkedHashMap<String, String>()
        val customSeqDir = layout.customSequencesDir
        if (customSeqDir.isDirectory && isContainedNonSymlink(extRootCanon, customSeqDir)) {
            customSeqDir.listFiles { f -> f.isFile && SAFE_CUSTOM_SEQUENCE_NAME_REGEX.matches(f.name) }
                .orEmpty()
                .sortedBy { it.name }
                .forEach { file ->
                    val rel = "$CUSTOM_SEQUENCES_PREFIX${file.name}"
                    if (!isSensitivePath(rel)) {
                        readFileIfRegularText(extRootCanon, file)?.let { customSeqMap[rel] = it }
                    }
                }
        }

        return FullDataBackupBundle(
            schemaVersion = 1,
            statsFiles = statsMap,
            calibrationFiles = calibMap,
            islandOverrideFiles = islandMap,
            internalUserFiles = internalMap,
            customSequenceFiles = customSeqMap,
        )
    }

    /** 将采集到的白名单用户数据导出为便携 ZIP 归档（含结构化 manifest 与各白名单文件，零凭据/盐/日志）。 */
    @Throws(IOException::class)
    fun writeZip(layout: StorageLayout, output: OutputStream) {
        val bundle = collect(layout)
        ZipOutputStream(output).use { zos ->
            writeZipEntry(zos, ZIP_BUNDLE_ENTRY, bundleJson.encodeToString(FullDataBackupBundle.serializer(), bundle))
            bundle.statsFiles.forEach { (rel, text) -> writeZipEntry(zos, rel, text) }
            bundle.calibrationFiles.forEach { (rel, text) -> writeZipEntry(zos, rel, text) }
            bundle.islandOverrideFiles.forEach { (rel, text) -> writeZipEntry(zos, rel, text) }
            bundle.customSequenceFiles.forEach { (rel, text) -> writeZipEntry(zos, rel, text) }
            bundle.internalUserFiles.forEach { (rel, text) -> writeZipEntry(zos, "$ZIP_INTERNAL_PREFIX$rel", text) }
        }
    }

    @Throws(IOException::class)
    fun exportZipBytes(layout: StorageLayout): ByteArray {
        val bos = ByteArrayOutputStream()
        writeZip(layout, bos)
        return bos.toByteArray()
    }

    /**
     * 安全解包全量备份 ZIP：
     * - 校验条目数、解压总量、路径穿越与敏感黑名单；
     * - 优先解析 `full_data_bundle.json`（兼容缺新字段的旧版 JSON），亦兼容仅包含平铺白名单文件的旧版 ZIP。
     */
    @Throws(IOException::class)
    fun readZip(input: InputStream): FullDataBackupBundle {
        val rawEntries = LinkedHashMap<String, String>()
        var entryCount = 0
        var totalBytes = 0
        val buffer = ByteArray(16 * 1024)
        ZipInputStream(input).use { zis ->
            while (true) {
                val entry = zis.nextEntry ?: break
                if (entry.isDirectory) {
                    zis.closeEntry()
                    continue
                }
                entryCount += 1
                if (entryCount > MAX_ZIP_ENTRIES) {
                    throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Backup ZIP exceeds entry limit ($MAX_ZIP_ENTRIES)")
                }
                val name = entry.name.replace('\\', '/').removePrefix("./")
                validateZipEntryName(name)
                val out = ByteArrayOutputStream()
                while (true) {
                    val read = zis.read(buffer)
                    if (read < 0) break
                    totalBytes += read
                    if (totalBytes > MAX_ZIP_TOTAL_BYTES) {
                        throw IOException("[${StorageErrorCode.IO_WRITE_FAILED}] Backup ZIP exceeds uncompressed size limit")
                    }
                    out.write(buffer, 0, read)
                }
                zis.closeEntry()
                rawEntries[name] = out.toString(StandardCharsets.UTF_8.name())
            }
        }

        rawEntries[ZIP_BUNDLE_ENTRY]?.let { manifestText ->
            return try {
                AppJson.Lenient.decodeFromString(FullDataBackupBundle.serializer(), manifestText)
            } catch (e: Exception) {
                if (e is CancellationException) throw e
                throw IOException("[${StorageErrorCode.IO_WRITE_FAILED}] Invalid $ZIP_BUNDLE_ENTRY payload", e)
            }
        }

        val stats = LinkedHashMap<String, String>()
        val calib = LinkedHashMap<String, String>()
        val islands = LinkedHashMap<String, String>()
        val internal = LinkedHashMap<String, String>()
        val customSeq = LinkedHashMap<String, String>()
        for ((name, text) in rawEntries) {
            when {
                name.startsWith(ZIP_INTERNAL_PREFIX) -> {
                    val rel = name.removePrefix(ZIP_INTERNAL_PREFIX)
                    validateInternalUserRelPath(rel)
                    internal[rel] = text
                }
                name.startsWith(CUSTOM_SEQUENCES_PREFIX) -> {
                    validateCustomSequenceRelPath(name)
                    customSeq[name] = text
                }
                name == CAST_CALIBRATION_REL || name.startsWith(PROFILES_PREFIX) -> {
                    validateCalibrationRelPath(name)
                    calib[name] = text
                }
                name.startsWith(ISLANDS_PREFIX) -> {
                    validateIslandOverrideRelPath(name)
                    islands[name] = text
                }
                else -> {
                    validateStatsRelPath(name)
                    stats[name] = text
                }
            }
        }
        return FullDataBackupBundle(
            schemaVersion = 1,
            statsFiles = stats,
            calibrationFiles = calib,
            islandOverrideFiles = islands,
            internalUserFiles = internal,
            customSequenceFiles = customSeq,
        )
    }

    @Throws(IOException::class)
    fun restoreZipWithRollback(
        layout: StorageLayout,
        zipBytes: ByteArray,
    ): FullDataRestoreTransaction = restoreWithRollback(layout, readZip(ByteArrayInputStream(zipBytes)))

    @Throws(IOException::class)
    fun restoreWithRollback(
        layout: StorageLayout,
        bundle: FullDataBackupBundle,
    ): FullDataRestoreTransaction {
        val rootCanon = layout.externalRoot.canonicalFile
        val plannedWrites = ArrayList<Pair<File, String>>(bundle.totalFileCount)

        // 动盘前完成全部敏感路径拦截、白名单路径、symlink 防护与 JSON 对象合法性前置校验
        for ((rel, text) in bundle.statsFiles) {
            validateStatsRelPath(rel)
            validateJsonObjectPayload(rel, text)
            plannedWrites += resolveContainedTarget(rootCanon, rel) to text
        }
        for ((rel, text) in bundle.calibrationFiles) {
            validateCalibrationRelPath(rel)
            validateJsonObjectPayload(rel, text)
            plannedWrites += resolveContainedTarget(rootCanon, rel) to text
        }
        for ((rel, text) in bundle.islandOverrideFiles) {
            validateIslandOverrideRelPath(rel)
            validateJsonObjectPayload(rel, text)
            plannedWrites += resolveContainedTarget(rootCanon, rel) to text
        }
        for ((rel, text) in bundle.customSequenceFiles) {
            validateCustomSequenceRelPath(rel)
            validateJsonObjectPayload(rel, text)
            plannedWrites += resolveContainedTarget(rootCanon, rel) to text
        }
        if (bundle.internalUserFiles.isNotEmpty()) {
            for ((rel, text) in bundle.internalUserFiles) {
                validateInternalUserRelPath(rel)
                validateJsonObjectPayload(rel, text)
            }
            val internalDir = layout.internalFilesDir
                ?: throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Internal files directory unavailable for restore")
            val internalRootCanon = internalDir.canonicalFile
            for ((rel, text) in bundle.internalUserFiles) {
                plannedWrites += resolveContainedTarget(internalRootCanon, rel) to text
            }
        }

        val writtenSnapshots = ArrayList<RestoredFileSnapshot>(plannedWrites.size)
        val transaction = FullDataRestoreTransaction(writtenSnapshots)
        try {
            for ((targetFile, payload) in plannedWrites) {
                // 既有文件若读取失败直接中止并抛 IOException，严禁记成 null 在回滚时误删原文件与 .bak
                val previousBytes: ByteArray? = when {
                    targetFile.isDirectory -> throw IOException("Backup restore target is a directory: ${targetFile.path}")
                    targetFile.exists() -> targetFile.readBytes()
                    else -> null
                }
                val backupFile = AtomicFileStore.backupFileFor(targetFile)
                val previousBackupBytes: ByteArray? = when {
                    previousBytes == null -> null
                    backupFile.isDirectory -> throw IOException("Backup mirror target is a directory: ${backupFile.path}")
                    backupFile.isFile && !isSymlinkSafe(backupFile) -> backupFile.readBytes()
                    else -> null
                }
                val writeRes = AtomicFileStore.writeTextAtomic(
                    target = targetFile,
                    content = payload,
                    maintainBackup = true,
                    rejectSymlink = true,
                    existingValidator = ::isValidJsonObjectText,
                )
                if (!writeRes.ok) {
                    throw IOException(
                        "[${writeRes.errorCode ?: StorageErrorCode.IO_WRITE_FAILED}] ${writeRes.errorMessage}",
                        writeRes.cause,
                    )
                }
                writtenSnapshots += RestoredFileSnapshot(
                    file = targetFile,
                    previousBytes = previousBytes,
                    previousBackupBytes = previousBackupBytes,
                )
            }
            return transaction
        } catch (e: Exception) {
            if (e is CancellationException) throw e
            transaction.rollback()
            throw e
        }
    }

    private fun writeZipEntry(zos: ZipOutputStream, name: String, text: String) {
        val entry = ZipEntry(name)
        zos.putNextEntry(entry)
        zos.write(text.toByteArray(StandardCharsets.UTF_8))
        zos.closeEntry()
    }

    private fun validateZipEntryName(name: String) {
        if (name.isBlank() || name.contains("..") || name.startsWith("/") || name.contains('\\')) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Unsafe ZIP entry path: $name")
        }
        if (name != ZIP_BUNDLE_ENTRY) {
            assertNotSensitiveBackupPath(name)
        }
    }

    private fun isSensitivePath(rel: String): Boolean {
        val lower = rel.replace('\\', '/').lowercase(Locale.ROOT)
        if (lower.startsWith("log/") || lower.startsWith("logs/") || "/log/" in lower || "/logs/" in lower) {
            return true
        }
        // 拦截常规缓存目录，但显式豁免受控白名单岛屿覆写路径 pi/cache/islands/<id>/user_overrides.json
        if ((lower.startsWith("cache/") || "/cache/" in lower) && !lower.startsWith(ISLANDS_PREFIX)) {
            return true
        }
        if (SENSITIVE_PATH_TOKENS.any { token -> token in lower }) return true
        if (SENSITIVE_SECRET_FILE_REGEX.containsMatchIn(lower)) return true
        if (SENSITIVE_EXTENSIONS.any { ext -> lower.endsWith(ext) }) return true
        return false
    }

    private fun assertNotSensitiveBackupPath(rel: String) {
        if (isSensitivePath(rel)) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Sensitive/excluded backup path rejected: $rel")
        }
    }

    private fun validateJsonObjectPayload(rel: String, payload: String) {
        if (!isValidJsonObjectText(payload)) {
            throw IOException("[${StorageErrorCode.IO_WRITE_FAILED}] Invalid or non-object JSON payload for $rel")
        }
    }

    private fun isValidJsonObjectText(text: String): Boolean {
        if (text.isBlank()) return false
        return try {
            validationJson.parseToJsonElement(text) is JsonObject
        } catch (e: Exception) {
            if (e is CancellationException) throw e
            false
        }
    }

    private fun validateStatsRelPath(rel: String) {
        assertNotSensitiveBackupPath(rel)
        if (rel in STATIC_STATS_REL_PATHS) return
        val prefix = "account_stats/accounts/"
        if (rel.startsWith(prefix)) {
            val rest = rel.removePrefix(prefix)
            val acctKey = rest.substringBefore('/')
            val sub = rest.substringAfter('/', missingDelimiterValue = "")
            if (SAFE_ACCOUNT_KEY_REGEX.matches(acctKey) && sub in ACCOUNT_SUB_FILES) return
        }
        throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Disallowed stats backup path: $rel")
    }

    private fun validateCalibrationRelPath(rel: String) {
        assertNotSensitiveBackupPath(rel)
        if (rel == CAST_CALIBRATION_REL) return
        if (rel.startsWith(PROFILES_PREFIX)) {
            val fileName = rel.removePrefix(PROFILES_PREFIX)
            if ('/' !in fileName && SAFE_PROFILE_NAME_REGEX.matches(fileName)) return
        }
        throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Disallowed calibration backup path: $rel")
    }

    private fun validateIslandOverrideRelPath(rel: String) {
        assertNotSensitiveBackupPath(rel)
        if (rel.startsWith(ISLANDS_PREFIX) && rel.endsWith("/$ISLAND_OVERRIDES_NAME")) {
            val middle = rel.removePrefix(ISLANDS_PREFIX).removeSuffix("/$ISLAND_OVERRIDES_NAME")
            if ('/' !in middle && SAFE_ISLAND_ID_REGEX.matches(middle)) return
        }
        throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Disallowed island override backup path: $rel")
    }

    private fun validateInternalUserRelPath(rel: String) {
        assertNotSensitiveBackupPath(rel)
        if (rel in STATIC_INTERNAL_USER_REL_PATHS) return
        throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Disallowed internal user backup path: $rel")
    }

    private fun validateCustomSequenceRelPath(rel: String) {
        assertNotSensitiveBackupPath(rel)
        if (rel.startsWith(CUSTOM_SEQUENCES_PREFIX)) {
            val fileName = rel.removePrefix(CUSTOM_SEQUENCES_PREFIX)
            if ('/' !in fileName && SAFE_CUSTOM_SEQUENCE_NAME_REGEX.matches(fileName)) return
        }
        throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Disallowed custom sequence backup path: $rel")
    }

    private fun resolveContainedTarget(rootCanon: File, rel: String): File {
        if (rel.contains("..") || rel.startsWith("/") || rel.contains('\\')) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Path traversal rejected: $rel")
        }
        val candidate = File(rootCanon, rel)
        val canon = candidate.canonicalFile
        if (!canon.path.startsWith(rootCanon.path + File.separator)) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Path escapes storage root: $rel")
        }
        var cursor: File? = candidate
        while (cursor != null && cursor != rootCanon) {
            if (runCatching { Files.isSymbolicLink(cursor.toPath()) }.getOrDefault(false)) {
                throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Symlink segment rejected: ${cursor.path}")
            }
            cursor = cursor.parentFile
        }
        return candidate
    }

    private fun isSymlinkSafe(file: File): Boolean =
        runCatching { Files.isSymbolicLink(file.toPath()) }.getOrDefault(false)

    /** 对称校验：目标及其每一级父目录直至 [rootCanon] 均严禁为符号链接，且 canonical 路径不逃逸存储根。 */
    private fun isContainedNonSymlink(rootCanon: File, candidate: File): Boolean {
        val canon = runCatching { candidate.canonicalFile }.getOrNull() ?: return false
        val rootPrefix = rootCanon.path.trimEnd(File.separatorChar) + File.separatorChar
        if (canon != rootCanon && !canon.path.startsWith(rootPrefix)) return false
        var cursor: File? = candidate
        while (cursor != null && cursor != rootCanon) {
            if (isSymlinkSafe(cursor)) return false
            val parent = cursor.parentFile
            if (parent == cursor) break
            cursor = parent
        }
        return true
    }

    private fun readFileIfRegularText(rootCanon: File, file: File): String? {
        if (!file.isFile || file.length() == 0L) return null
        if (!isContainedNonSymlink(rootCanon, file)) return null
        return runCatching { file.readText(StandardCharsets.UTF_8) }
            .getOrNull()
            ?.takeIf(String::isNotBlank)
    }
}
