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
import kotlin.coroutines.cancellation.CancellationException
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.JsonObject
import timber.log.Timber

/**
 * 可选全量用户数据扩展包：覆盖钓鱼/收获/图鉴/拾取/每日待办/居民图鉴账本、
 * 杂交种花工作台状态、自定义动作序列、实机校准 Profile、抛竿校准、岛屿用户覆盖与星球蓝图包。
 *
 * 新增字段均带空默认值，保持与不含新段的旧版备份 JSON/ZIP 100% 向后兼容。
 * 二进制实机框选 ROI 裁剪图由 [FullDataBackupPayload] 独立承载，绝不塞入 JSON。
 * 安全红线：严禁采集或写回 `account_salt.bin`、明文 UID、解锁手势、本机蓝图施工锁 `journal.json`、
 * Keystore/Secret SharedPrefs 或任何日志缓存。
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
    /** 星球蓝图包索引与定义（`pi/overrides/blueprints/index.json` 与 `<packId>.json`，明确排除本机施工锁 `journal.json`）。 */
    val blueprintFiles: Map<String, String> = emptyMap(),
) {
    val totalFileCount: Int
        get() = statsFiles.size +
            calibrationFiles.size +
            islandOverrideFiles.size +
            internalUserFiles.size +
            customSequenceFiles.size +
            blueprintFiles.size
}

/** 单个文件恢复前的原始字节快照（含主文件与原 `.bak` 镜像），保证回滚不污染原有 `.bak`。 */
internal data class RestoredFileSnapshot(
    val file: File,
    val previousBytes: ByteArray?,
    val previousBackupBytes: ByteArray?,
)

/** 全量数据恢复事务句柄：保存主文件与 `.bak` 原始字节快照及新建父目录清单，确保回滚无损复原且不污染 `.bak`。 */
internal class FullDataRestoreTransaction(
    private val previousSnapshots: List<RestoredFileSnapshot>,
    private val createdDirectories: List<File> = emptyList(),
) {
    fun rollback() {
        for (snapshot in previousSnapshots.asReversed()) {
            val file = snapshot.file
            val backupFile = AtomicFileStore.backupFileFor(file)
            val previousBytes = snapshot.previousBytes
            val previousBackupBytes = snapshot.previousBackupBytes

            if (previousBytes == null && previousBackupBytes == null) {
                runCatching { AtomicFileStore.deleteWithBackup(file) }
                    .onFailure { Timber.e(it, "Failed to delete newly restored file during rollback: %s", file.path) }
                continue
            }

            if (previousBytes == null) {
                // 恢复前主文件不存在但存在孤儿 .bak：仅删本次新建主文件与残留 .tmp，完整复原原孤儿 .bak
                deletePrimaryAndTempsOnly(file)
            } else {
                // 回滚主文件禁用 maintainBackup，防止将已撤销的失败新载荷写入 .bak 造成镜像污染；支持 0 字节原快照
                val res = restoreRawBytesAtomic(target = file, bytes = previousBytes)
                if (!res.ok) {
                    Timber.e(res.cause, "Failed to restore previous bytes during rollback: %s", file.path)
                }
            }

            if (previousBackupBytes != null) {
                val bakRes = restoreRawBytesAtomic(target = backupFile, bytes = previousBackupBytes)
                if (!bakRes.ok) {
                    Timber.e(bakRes.cause, "Failed to restore previous .bak bytes during rollback: %s", backupFile.path)
                }
            } else if (backupFile.exists()) {
                runCatching {
                    if (!FullDataBackupHelper.isSymlinkSafe(backupFile)) backupFile.delete()
                }.onFailure {
                    Timber.w(it, "Failed to clean newly created .bak during rollback: %s", backupFile.path)
                }
            }
        }

        // 按路径深度从深到浅清理本次恢复新建的空父目录（File.delete 仅删空目录，绝不误删已有用户文件的目录）
        val dirsDeepestFirst = createdDirectories.sortedByDescending { it.toPath().nameCount }
        for (dir in dirsDeepestFirst) {
            if (!dir.isDirectory || FullDataBackupHelper.isSymlinkSafe(dir)) continue
            try {
                dir.delete()
            } catch (e: Exception) {
                if (e is CancellationException) throw e
                Timber.w(e, "Failed to clean newly created directory during rollback: %s", dir.path)
            }
        }
    }

    private fun restoreRawBytesAtomic(target: File, bytes: ByteArray) =
        if (bytes.isEmpty()) {
            // 专门的 0 字节原子回写路径：避免触发 AtomicFileStore.writeBytesAtomic 对空载荷的保护拒绝
            AtomicFileStore.writeStreamAtomic(
                target = target,
                maintainBackup = false,
                rejectSymlink = true,
                allowEmpty = true,
            ) { true }
        } else {
            AtomicFileStore.writeBytesAtomic(
                target = target,
                bytes = bytes,
                maintainBackup = false,
                rejectSymlink = true,
            )
        }

    private fun deletePrimaryAndTempsOnly(primaryFile: File) {
        try {
            if (primaryFile.exists() && !FullDataBackupHelper.isSymlinkSafe(primaryFile)) {
                primaryFile.delete()
            }
            val parent = primaryFile.parentFile
            if (parent != null && parent.isDirectory) {
                val tmpPrefix = "${primaryFile.name}."
                parent.listFiles { f -> f.isFile && f.name.startsWith(tmpPrefix) && f.name.endsWith(".tmp") }
                    .orEmpty()
                    .forEach { tmp ->
                        if (!FullDataBackupHelper.isSymlinkSafe(tmp)) tmp.delete()
                    }
            }
        } catch (e: Exception) {
            if (e is CancellationException) throw e
            Timber.e(e, "Failed to clean newly created primary file during rollback: %s", primaryFile.path)
        }
    }
}

/**
 * 一键全量备份采集器、白名单事务恢复器与安全 ZIP 封包/解包器。
 */
internal object FullDataBackupHelper {

    private val validationJson = AppJson.Strict

    private val SAFE_ACCOUNT_KEY_REGEX = Regex("^acct_[0-9a-f]{16}$")
    private val SAFE_PROFILE_NAME_REGEX = Regex("^[A-Za-z0-9._-]{1,64}\\.json$")
    private val SAFE_CUSTOM_SEQUENCE_NAME_REGEX = Regex("^[A-Za-z0-9._-]{1,64}\\.json$")
    private val SAFE_ISLAND_ID_REGEX = Regex("^[A-Za-z0-9_-]{1,64}$")

    internal const val FLOWER_WORKBENCH_REL_PATH = "flower_workbench_state.json"
    internal const val ZIP_BUNDLE_ENTRY = FullDataBackupZipCodec.ZIP_BUNDLE_ENTRY
    internal const val ZIP_INTERNAL_PREFIX = FullDataBackupZipCodec.ZIP_INTERNAL_PREFIX

    private val STATIC_STATS_REL_PATHS = listOf(
        "fishing_stats/ledger.json",
        "harvest_stats/harvest_ledger.json",
        "account_stats/account_index.json",
        "account_stats/hourly_stats.json",
        "account_stats/album_default/album_progress.json",
        "account_stats/daily_todo_default/daily_todo.json",
        "account_stats/neighbors_default/settled_neighbors.json",
        "account_stats/pickup_default/pickup_ledger.json",
        "account_stats/backpack_default/cooking_backpack.json",
        "account_stats/backpack_default/backpack_inventory.json",
        "account_stats/backpack_default/craft_queue_runtime.json",
    )

    /** 账号目录下纯 JSON 文本账本清单；二进制自定义头像 `avatar.png` 由 [FullDataBackupAssets.collectAccountAvatars] 独立按二进制打包与校验，严禁混入 UTF-8 文本管线。 */
    private val ACCOUNT_SUB_FILES = listOf(
        "fishing/ledger.json",
        "harvest/harvest_ledger.json",
        "album/album_progress.json",
        "daily_todo/daily_todo.json",
        "neighbors/settled_neighbors.json",
        "pickup/pickup_ledger.json",
        "backpack/cooking_backpack.json",
        "backpack/backpack_inventory.json",
        "backpack/craft_queue_runtime.json",
        "hourly_stats.json",
    )

    private val STATIC_INTERNAL_USER_REL_PATHS = listOf(
        FLOWER_WORKBENCH_REL_PATH,
    )

    internal const val CAST_CALIBRATION_REL = "pi/overrides/cast_calibration.json"
    internal const val PROFILES_PREFIX = "pi/overrides/profiles/"
    internal const val ISLANDS_PREFIX = "pi/cache/islands/"
    private const val ISLAND_OVERRIDES_NAME = "user_overrides.json"
    internal const val CUSTOM_SEQUENCES_PREFIX = "custom_sequences/"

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
        // 统一先将根路径规范化再派生所有相对子路径：豁免 Android `/sdcard`、`/data/data` 等根路径祖先符号链接，
        // 同时保持根目录内部任意层级符号链接 100% 拦截。
        val extRootCanon = layout.externalRoot.canonicalFile
        val internalRootCanon = layout.internalFilesDir?.takeIf { it.isDirectory }?.canonicalFile
        return collectCanonical(extRootCanon = extRootCanon, internalRootCanon = internalRootCanon)
    }

    /** 采集完整用户数据载荷：结构化 JSON 包（含蓝图）+ 独立二进制实机框选 ROI 裁剪图与账号自定义头像。 */
    @Throws(IOException::class)
    fun collectPayload(layout: StorageLayout): FullDataBackupPayload {
        val extRootCanon = layout.externalRoot.canonicalFile
        val internalRootCanon = layout.internalFilesDir?.takeIf { it.isDirectory }?.canonicalFile
        val bundle = collectCanonical(extRootCanon = extRootCanon, internalRootCanon = internalRootCanon)
        val images = FullDataBackupAssets.collectCalibrationImages(extRootCanon)
        val avatars = FullDataBackupAssets.collectAccountAvatars(extRootCanon)
        return FullDataBackupPayload(
            bundle = bundle,
            calibrationImages = images,
            accountAvatars = avatars,
        )
    }

    private fun collectCanonical(
        extRootCanon: File,
        internalRootCanon: File?,
    ): FullDataBackupBundle {
        val canonLayout = StorageLayout(externalRoot = extRootCanon, internalFilesDir = internalRootCanon)
        val statsMap = LinkedHashMap<String, String>()
        for (rel in STATIC_STATS_REL_PATHS) {
            readFileIfRegularText(extRootCanon, File(extRootCanon, rel))?.let { statsMap[rel] = it }
        }
        val accountsDir = canonLayout.accountsDir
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
        readFileIfRegularText(extRootCanon, canonLayout.castCalibrationFile)?.let { calibMap[CAST_CALIBRATION_REL] = it }
        val profilesDir = canonLayout.calibrationProfilesDir
        if (profilesDir.isDirectory && isContainedNonSymlink(extRootCanon, profilesDir)) {
            profilesDir.listFiles { f -> f.isFile && SAFE_PROFILE_NAME_REGEX.matches(f.name) }
                .orEmpty()
                .sortedBy { it.name }
                .forEach { file ->
                    readFileIfRegularText(extRootCanon, file)?.let { calibMap["$PROFILES_PREFIX${file.name}"] = it }
                }
        }

        val islandMap = LinkedHashMap<String, String>()
        val islandsDir = canonLayout.islandsCacheDir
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
        if (internalRootCanon != null) {
            for (rel in STATIC_INTERNAL_USER_REL_PATHS) {
                readFileIfRegularText(internalRootCanon, File(internalRootCanon, rel))?.let { internalMap[rel] = it }
            }
        }

        val customSeqMap = LinkedHashMap<String, String>()
        val customSeqDir = canonLayout.customSequencesDir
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

        val blueprintMap = FullDataBackupAssets.collectBlueprints(extRootCanon)

        return FullDataBackupBundle(
            schemaVersion = 1,
            statsFiles = statsMap,
            calibrationFiles = calibMap,
            islandOverrideFiles = islandMap,
            internalUserFiles = internalMap,
            customSequenceFiles = customSeqMap,
            blueprintFiles = blueprintMap,
        )
    }

    /** 将采集到的白名单用户数据（含蓝图与二进制裁剪图）导出为便携 ZIP 归档（零凭据/盐/日志）。 */
    @Throws(IOException::class)
    fun writeZip(layout: StorageLayout, output: OutputStream) {
        FullDataBackupZipCodec.writeFullArchiveZip(
            configBackup = null,
            payload = collectPayload(layout),
            output = output,
        )
    }

    @Throws(IOException::class)
    fun exportZipBytes(layout: StorageLayout): ByteArray {
        val bos = ByteArrayOutputStream()
        writeZip(layout, bos)
        return bos.toByteArray()
    }

    /** 安全解包全量备份 ZIP 并返回 JSON 文本包（兼容旧调用方）。 */
    @Throws(IOException::class)
    fun readZip(input: InputStream): FullDataBackupBundle =
        FullDataBackupZipCodec.readArchiveZip(input).payload.bundle

    /** 安全解包全量备份 ZIP 并返回完整载荷（JSON 包 + 二进制实机框选图）。 */
    @Throws(IOException::class)
    fun readZipPayload(input: InputStream): FullDataBackupPayload =
        FullDataBackupZipCodec.readArchiveZip(input).payload

    @Throws(IOException::class)
    fun restoreZipWithRollback(
        layout: StorageLayout,
        zipBytes: ByteArray,
    ): FullDataRestoreTransaction =
        restoreWithRollback(layout, readZipPayload(ByteArrayInputStream(zipBytes)))

    @Throws(IOException::class)
    fun restoreWithRollback(
        layout: StorageLayout,
        bundle: FullDataBackupBundle,
    ): FullDataRestoreTransaction =
        restoreWithRollback(layout, FullDataBackupPayload(bundle = bundle))

    /** 动盘前全量校验文本包路径白名单、敏感路径与 JSON 对象合法性，供解包与恢复共用。 */
    @Throws(IOException::class)
    fun validateBundleEntries(bundle: FullDataBackupBundle) {
        for ((rel, text) in bundle.statsFiles) {
            validateStatsRelPath(rel)
            validateJsonObjectPayload(rel, text)
        }
        for ((rel, text) in bundle.calibrationFiles) {
            validateCalibrationRelPath(rel)
            validateJsonObjectPayload(rel, text)
        }
        for ((rel, text) in bundle.islandOverrideFiles) {
            validateIslandOverrideRelPath(rel)
            validateJsonObjectPayload(rel, text)
        }
        for ((rel, text) in bundle.customSequenceFiles) {
            validateCustomSequenceRelPath(rel)
            validateJsonObjectPayload(rel, text)
        }
        for ((rel, text) in bundle.blueprintFiles) {
            FullDataBackupAssets.validateBlueprintRelPath(rel)
            validateJsonObjectPayload(rel, text)
        }
        for ((rel, text) in bundle.internalUserFiles) {
            validateInternalUserRelPath(rel)
            validateJsonObjectPayload(rel, text)
        }
    }

    private sealed interface PlannedWrite {
        val targetFile: File
        val storageRootCanon: File
        data class JsonText(
            override val targetFile: File,
            override val storageRootCanon: File,
            val text: String,
        ) : PlannedWrite
        data class BinaryBytes(
            override val targetFile: File,
            override val storageRootCanon: File,
            val bytes: ByteArray,
        ) : PlannedWrite
    }

    /**
     * 原子事务恢复全量用户数据（JSON 文本 + 蓝图 + 二进制实机框选图）：
     * - 动盘前完成全部白名单路径、敏感黑名单、symlink（含 `.bak` 悬空软链）、JSON 语法与图片魔数前置校验；
     * - 逐文件落盘前记录原主文件、原 `.bak`（含孤儿 `.bak` 与 0 字节文件）及新建父目录清单；
     * - 写盘前即入栈事务快照，确保即使 Step 2 改写 `.bak` 后 Step 3 原子移动失败，回滚也能完整复原并清理新建空目录。
     */
    @Throws(IOException::class)
    fun restoreWithRollback(
        layout: StorageLayout,
        payload: FullDataBackupPayload,
    ): FullDataRestoreTransaction {
        val bundle = payload.bundle
        val rootCanon = layout.externalRoot.canonicalFile
        val plannedWrites = ArrayList<PlannedWrite>(payload.totalFileCount)

        // 动盘前完成全部敏感路径拦截、白名单路径、symlink 防护、JSON 对象合法性与图片魔数前置校验
        validateBundleEntries(bundle)
        for ((rel, text) in bundle.statsFiles) {
            plannedWrites += PlannedWrite.JsonText(resolveContainedTarget(rootCanon, rel), rootCanon, text)
        }
        for ((rel, text) in bundle.calibrationFiles) {
            plannedWrites += PlannedWrite.JsonText(resolveContainedTarget(rootCanon, rel), rootCanon, text)
        }
        for ((rel, text) in bundle.islandOverrideFiles) {
            plannedWrites += PlannedWrite.JsonText(resolveContainedTarget(rootCanon, rel), rootCanon, text)
        }
        for ((rel, text) in bundle.customSequenceFiles) {
            plannedWrites += PlannedWrite.JsonText(resolveContainedTarget(rootCanon, rel), rootCanon, text)
        }
        for ((rel, text) in bundle.blueprintFiles) {
            plannedWrites += PlannedWrite.JsonText(resolveContainedTarget(rootCanon, rel), rootCanon, text)
        }
        if (bundle.internalUserFiles.isNotEmpty()) {
            val internalDir = layout.internalFilesDir
                ?: throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Internal files directory unavailable for restore")
            val internalRootCanon = internalDir.canonicalFile
            for ((rel, text) in bundle.internalUserFiles) {
                plannedWrites += PlannedWrite.JsonText(resolveContainedTarget(internalRootCanon, rel), internalRootCanon, text)
            }
        }
        for ((rel, bytes) in payload.calibrationImages) {
            FullDataBackupAssets.validateCalibrationImageRelPath(rel)
            FullDataBackupAssets.validateCalibrationImagePayload(rel, bytes)
            plannedWrites += PlannedWrite.BinaryBytes(resolveContainedTarget(rootCanon, rel), rootCanon, bytes)
        }
        for ((rel, bytes) in payload.accountAvatars) {
            FullDataBackupAssets.validateAccountAvatarRelPath(rel)
            FullDataBackupAssets.validateAccountAvatarPayload(rel, bytes)
            plannedWrites += PlannedWrite.BinaryBytes(resolveContainedTarget(rootCanon, rel), rootCanon, bytes)
        }

        val writtenSnapshots = ArrayList<RestoredFileSnapshot>(plannedWrites.size)
        val createdDirs = ArrayList<File>()
        val createdDirSet = HashSet<String>()
        val transaction = FullDataRestoreTransaction(writtenSnapshots, createdDirs)
        try {
            for (write in plannedWrites) {
                val targetFile = write.targetFile
                // 既有文件若为目录/符号链接或读取失败直接中止，严禁记成 null 在回滚时误删原文件与 .bak
                val previousBytes: ByteArray? = when {
                    isSymlinkSafe(targetFile) -> throw IOException(
                        "[${StorageErrorCode.PATH_UNSAFE}] Symlink restore target rejected: ${targetFile.path}",
                    )
                    targetFile.isDirectory -> throw IOException("Backup restore target is a directory: ${targetFile.path}")
                    targetFile.exists() -> targetFile.readBytes()
                    else -> null
                }
                val backupFile = AtomicFileStore.backupFileFor(targetFile)
                // 直接判 isSymlinkSafe（不带 exists()），以拦住指向不存在目标的悬空 .bak 软链
                if (isSymlinkSafe(backupFile)) {
                    throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Symlink backup mirror rejected: ${backupFile.path}")
                }
                // 无论主文件是否存在都独立快照原 .bak，保护孤儿 .bak 不被回滚误删
                val previousBackupBytes: ByteArray? = when {
                    backupFile.isDirectory -> throw IOException("Backup mirror target is a directory: ${backupFile.path}")
                    backupFile.exists() -> backupFile.readBytes()
                    else -> null
                }
                // 记录本次将新建的各级父目录（直至存储根），供回滚时从深到浅清理空目录
                collectMissingParentDirs(
                    targetFile = targetFile,
                    storageRootCanon = write.storageRootCanon,
                    seenPaths = createdDirSet,
                    out = createdDirs,
                )
                // 落盘前即把快照入栈：即使 AtomicFileStore Step 2 改写 .bak 后 Step 3 失败也能完整回滚
                writtenSnapshots += RestoredFileSnapshot(
                    file = targetFile,
                    previousBytes = previousBytes,
                    previousBackupBytes = previousBackupBytes,
                )
                val writeRes = when (write) {
                    is PlannedWrite.JsonText -> AtomicFileStore.writeTextAtomic(
                        target = targetFile,
                        content = write.text,
                        maintainBackup = true,
                        rejectSymlink = true,
                        existingValidator = ::isValidJsonObjectText,
                    )
                    is PlannedWrite.BinaryBytes -> AtomicFileStore.writeBytesAtomic(
                        target = targetFile,
                        bytes = write.bytes,
                        maintainBackup = true,
                        rejectSymlink = true,
                    )
                }
                if (!writeRes.ok) {
                    throw IOException(
                        "[${writeRes.errorCode ?: StorageErrorCode.IO_WRITE_FAILED}] ${writeRes.errorMessage}",
                        writeRes.cause,
                    )
                }
            }
            return transaction
        } catch (t: Throwable) {
            transaction.rollback()
            throw t
        }
    }

    private fun collectMissingParentDirs(
        targetFile: File,
        storageRootCanon: File,
        seenPaths: MutableSet<String>,
        out: MutableList<File>,
    ) {
        var cursor: File? = targetFile.parentFile
        while (cursor != null && cursor != storageRootCanon) {
            if (cursor.exists()) break
            if (seenPaths.add(cursor.path)) {
                out += cursor
            }
            val parent = cursor.parentFile
            if (parent == cursor) break
            cursor = parent
        }
    }

    internal fun isSensitivePath(rel: String): Boolean {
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

    internal fun assertNotSensitiveBackupPath(rel: String) {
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

    internal fun validateStatsRelPath(rel: String) {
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

    internal fun validateCalibrationRelPath(rel: String) {
        assertNotSensitiveBackupPath(rel)
        if (rel == CAST_CALIBRATION_REL) return
        if (rel.startsWith(PROFILES_PREFIX)) {
            val fileName = rel.removePrefix(PROFILES_PREFIX)
            if ('/' !in fileName && SAFE_PROFILE_NAME_REGEX.matches(fileName)) return
        }
        throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Disallowed calibration backup path: $rel")
    }

    internal fun validateIslandOverrideRelPath(rel: String) {
        assertNotSensitiveBackupPath(rel)
        if (rel.startsWith(ISLANDS_PREFIX) && rel.endsWith("/$ISLAND_OVERRIDES_NAME")) {
            val middle = rel.removePrefix(ISLANDS_PREFIX).removeSuffix("/$ISLAND_OVERRIDES_NAME")
            if ('/' !in middle && SAFE_ISLAND_ID_REGEX.matches(middle)) return
        }
        throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Disallowed island override backup path: $rel")
    }

    internal fun validateInternalUserRelPath(rel: String) {
        assertNotSensitiveBackupPath(rel)
        if (rel in STATIC_INTERNAL_USER_REL_PATHS) return
        throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Disallowed internal user backup path: $rel")
    }

    internal fun validateCustomSequenceRelPath(rel: String) {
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
        // 先自底向上检查候选路径及其全部父目录是否为符号链接，避免 canonicalFile 提前解析漏过目录软链
        var cursor: File? = candidate
        while (cursor != null && cursor != rootCanon) {
            if (isSymlinkSafe(cursor)) {
                throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Symlink segment rejected: ${cursor.path}")
            }
            val parent = cursor.parentFile
            if (parent == cursor) break
            cursor = parent
        }
        val canon = candidate.canonicalFile
        val rootPrefix = rootCanon.path.trimEnd(File.separatorChar) + File.separatorChar
        if (!canon.path.startsWith(rootPrefix)) {
            throw IOException("[${StorageErrorCode.PATH_UNSAFE}] Path escapes storage root: $rel")
        }
        return candidate
    }

    internal fun isSymlinkSafe(file: File): Boolean =
        runCatching { Files.isSymbolicLink(file.toPath()) }.getOrDefault(false)

    /** 对称校验：目标及其每一级父目录直至 [rootCanon] 均严禁为符号链接，且 canonical 路径不逃逸存储根。 */
    internal fun isContainedNonSymlink(rootCanon: File, candidate: File): Boolean {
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
