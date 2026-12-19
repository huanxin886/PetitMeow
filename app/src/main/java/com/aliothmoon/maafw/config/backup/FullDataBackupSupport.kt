package com.aliothmoon.maafw.config.backup

import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import java.io.File
import java.io.IOException
import java.nio.charset.StandardCharsets
import java.nio.file.Files
import kotlin.coroutines.cancellation.CancellationException
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import timber.log.Timber

/**
 * 可选全量用户数据扩展包：覆盖钓鱼/收获/图鉴账本、实机校准 Profile、抛竿校准与岛屿用户覆盖。
 *
 * 安全红线：严禁采集或写回 `account_salt.bin`、明文 UID、解锁手势或任何本地凭据。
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
) {
    val totalFileCount: Int
        get() = statsFiles.size + calibrationFiles.size + islandOverrideFiles.size
}

/** 全量数据恢复事务句柄：保存原始字节快照，确保回滚绝不因解码失败误删既有文件与 `.bak`。 */
internal class FullDataRestoreTransaction(
    private val previousSnapshots: List<Pair<File, ByteArray?>>,
) {
    fun rollback() {
        for ((file, previousBytes) in previousSnapshots.asReversed()) {
            if (previousBytes == null) {
                runCatching { AtomicFileStore.deleteWithBackup(file) }
                    .onFailure { Timber.e(it, "Failed to delete newly restored file during rollback: %s", file.path) }
            } else {
                val res = AtomicFileStore.writeBytesAtomic(
                    target = file,
                    bytes = previousBytes,
                    maintainBackup = true,
                )
                if (!res.ok) {
                    Timber.e(res.cause, "Failed to restore previous bytes during rollback: %s", file.path)
                }
            }
        }
    }
}

/**
 * 一键全量备份采集器与白名单事务恢复器。
 */
internal object FullDataBackupHelper {

    private val validationJson = Json { ignoreUnknownKeys = true }
    private val SAFE_ACCOUNT_KEY_REGEX = Regex("^acct_[0-9a-f]{16}$")
    private val SAFE_PROFILE_NAME_REGEX = Regex("^[A-Za-z0-9._-]{1,64}\\.json$")
    private val SAFE_ISLAND_ID_REGEX = Regex("^[A-Za-z0-9_-]{1,64}$")

    private val STATIC_STATS_REL_PATHS = listOf(
        "fishing_stats/ledger.json",
        "harvest_stats/harvest_ledger.json",
        "account_stats/account_index.json",
        "account_stats/hourly_stats.json",
        "account_stats/album_default/album_progress.json",
    )

    private val ACCOUNT_SUB_FILES = listOf(
        "fishing/ledger.json",
        "harvest/harvest_ledger.json",
        "album/album_progress.json",
        "hourly_stats.json",
    )

    private const val CAST_CALIBRATION_REL = "pi/overrides/cast_calibration.json"
    private const val PROFILES_PREFIX = "pi/overrides/profiles/"
    private const val ISLANDS_PREFIX = "pi/cache/islands/"
    private const val ISLAND_OVERRIDES_NAME = "user_overrides.json"

    fun collect(layout: StorageLayout): FullDataBackupBundle {
        val statsMap = LinkedHashMap<String, String>()
        for (rel in STATIC_STATS_REL_PATHS) {
            readFileIfRegularText(File(layout.externalRoot, rel))?.let { statsMap[rel] = it }
        }
        val accountsDir = layout.accountsDir
        if (accountsDir.isDirectory) {
            accountsDir.listFiles { f -> f.isDirectory && SAFE_ACCOUNT_KEY_REGEX.matches(f.name) }
                .orEmpty()
                .sortedBy { it.name }
                .forEach { accountDir ->
                    for (sub in ACCOUNT_SUB_FILES) {
                        val rel = "account_stats/accounts/${accountDir.name}/$sub"
                        readFileIfRegularText(File(accountDir, sub))?.let { statsMap[rel] = it }
                    }
                }
        }

        val calibMap = LinkedHashMap<String, String>()
        readFileIfRegularText(layout.castCalibrationFile)?.let { calibMap[CAST_CALIBRATION_REL] = it }
        val profilesDir = layout.calibrationProfilesDir
        if (profilesDir.isDirectory) {
            profilesDir.listFiles { f -> f.isFile && SAFE_PROFILE_NAME_REGEX.matches(f.name) }
                .orEmpty()
                .sortedBy { it.name }
                .forEach { file ->
                    readFileIfRegularText(file)?.let { calibMap["$PROFILES_PREFIX${file.name}"] = it }
                }
        }

        val islandMap = LinkedHashMap<String, String>()
        val islandsDir = layout.islandsCacheDir
        if (islandsDir.isDirectory) {
            islandsDir.listFiles { f -> f.isDirectory && SAFE_ISLAND_ID_REGEX.matches(f.name) }
                .orEmpty()
                .sortedBy { it.name }
                .forEach { islandDir ->
                    val overrideFile = File(islandDir, ISLAND_OVERRIDES_NAME)
                    readFileIfRegularText(overrideFile)?.let {
                        islandMap["$ISLANDS_PREFIX${islandDir.name}/$ISLAND_OVERRIDES_NAME"] = it
                    }
                }
        }

        return FullDataBackupBundle(
            schemaVersion = 1,
            statsFiles = statsMap,
            calibrationFiles = calibMap,
            islandOverrideFiles = islandMap,
        )
    }

    @Throws(IOException::class)
    fun restoreWithRollback(
        layout: StorageLayout,
        bundle: FullDataBackupBundle,
    ): FullDataRestoreTransaction {
        val rootCanon = layout.externalRoot.canonicalFile
        val plannedWrites = ArrayList<Pair<File, String>>(bundle.totalFileCount)

        // 动盘前完成全部白名单路径、symlink 防护与 JSON 对象合法性前置校验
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

        val writtenSnapshots = ArrayList<Pair<File, ByteArray?>>(plannedWrites.size)
        val transaction = FullDataRestoreTransaction(writtenSnapshots)
        try {
            for ((targetFile, payload) in plannedWrites) {
                // 既有文件若读取失败直接中止并抛 IOException，严禁记成 null 在回滚时误删原文件与 .bak
                val previousBytes: ByteArray? = when {
                    targetFile.isDirectory -> throw IOException("Backup restore target is a directory: ${targetFile.path}")
                    targetFile.exists() -> targetFile.readBytes()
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
                writtenSnapshots += targetFile to previousBytes
            }
            return transaction
        } catch (e: Exception) {
            if (e is CancellationException) throw e
            transaction.rollback()
            throw e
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
        if (rel == CAST_CALIBRATION_REL) return
        if (rel.startsWith(PROFILES_PREFIX)) {
            val fileName = rel.removePrefix(PROFILES_PREFIX)
            if ('/' !in fileName && SAFE_PROFILE_NAME_REGEX.matches(fileName)) return
        }
        throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Disallowed calibration backup path: $rel")
    }

    private fun validateIslandOverrideRelPath(rel: String) {
        if (rel.startsWith(ISLANDS_PREFIX) && rel.endsWith("/$ISLAND_OVERRIDES_NAME")) {
            val middle = rel.removePrefix(ISLANDS_PREFIX).removeSuffix("/$ISLAND_OVERRIDES_NAME")
            if ('/' !in middle && SAFE_ISLAND_ID_REGEX.matches(middle)) return
        }
        throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Disallowed island override backup path: $rel")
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

    private fun readFileIfRegularText(file: File): String? {
        if (!file.isFile || file.length() == 0L) return null
        if (runCatching { Files.isSymbolicLink(file.toPath()) }.getOrDefault(false)) return null
        return runCatching { file.readText(StandardCharsets.UTF_8) }
            .getOrNull()
            ?.takeIf(String::isNotBlank)
    }
}
