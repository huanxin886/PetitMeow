package io.github.huanxin886.petitmeow.core.storage

import java.io.File
import java.io.IOException
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import kotlin.coroutines.cancellation.CancellationException
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json

/** 单个链式版本迁移步骤（强制 `toVersion == fromVersion + 1` 且可幂等重跑）。 */
interface StorageMigrationStep {
    val fromVersion: Int
    val toVersion: Int
    val name: String

    /** 相对于 `StorageLayout.externalRoot` 的受影响文件或目录，升级前自动对其打轻量快照。 */
    val affectedPaths: List<String>

    /** 执行本步迁移；失败时抛出 [StorageMigrationException] 或任意异常触发自动回滚，返回简短摘要。 */
    fun migrate(context: StorageMigrationContext): String
}

/** 传给每个迁移步骤的上下文，封装布局与时钟。 */
data class StorageMigrationContext(
    val layout: StorageLayout,
    val fromVersion: Int,
    val toVersion: Int,
    val nowEpochMs: Long,
)

/** 迁移步骤内部显式携带 `STORAGE_*` 错误码的受控异常。 */
class StorageMigrationException(
    val errorCode: String,
    message: String,
    cause: Throwable? = null,
) : IOException(message, cause)

@Serializable
data class AppliedMigrationRecord(
    val fromVersion: Int,
    val toVersion: Int,
    val name: String,
    val appliedAtMs: Long,
    val summary: String = "",
)

@Serializable
data class StorageMigrationState(
    val version: Int = 0,
    val updatedAtMs: Long = 0L,
    val appliedMigrations: List<AppliedMigrationRecord> = emptyList(),
)

/** 链式迁移执行结果。 */
sealed interface StorageMigrationResult {
    data class UpToDate(val version: Int) : StorageMigrationResult

    data class Migrated(
        val fromVersion: Int,
        val toVersion: Int,
        val appliedSteps: List<String>,
        val snapshotDir: File?,
    ) : StorageMigrationResult

    data class Failed(
        val errorCode: String,
        val fromVersion: Int,
        val targetVersion: Int,
        val failedStep: String?,
        val rolledBack: Boolean,
        val message: String,
        val snapshotDir: File? = null,
        val cause: Throwable? = null,
    ) : StorageMigrationResult
}

/**
 * 统一链式存储迁移引擎：
 * - 实例级互斥防并发重入，按 `vN -> vN+1` 严格顺序执行迁移；
 * - 升级前仅对受影响目录/文件打轻量快照（拒绝自包含 `storage_meta` 与不可读目录静默跳过）；
 * - 任一步失败时采用“先拷至临时兄弟目录 -> 核验 -> 交换替换”安全回滚，绝不先删原目录再拷；
 * - `schema_version.json` 双损坏时显式返回 `STORAGE_DUAL_CORRUPTION` 拒绝盲目重跑迁移链。
 */
class StorageMigrationEngine(
    private val layout: StorageLayout,
    private val steps: List<StorageMigrationStep>,
    private val clock: () -> Long = System::currentTimeMillis,
    private val maxRetainedSnapshots: Int = 3,
) {
    private val lock = Any()
    private val json = Json {
        ignoreUnknownKeys = true
        encodeDefaults = true
        prettyPrint = true
    }

    private data class SnapshotEntry(
        val relativePath: String,
        val targetFile: File,
        val backupFile: File,
        val existedBefore: Boolean,
        val wasDirectory: Boolean,
    )

    val targetVersion: Int = steps.maxOfOrNull { it.toVersion } ?: 0

    fun currentState(): StorageMigrationState = synchronized(lock) {
        when (val read = readStateResult()) {
            is AtomicReadResult.Loaded -> read.value
            is AtomicReadResult.RecoveredFromBackup -> read.value
            AtomicReadResult.NotFound, is AtomicReadResult.Corrupted -> StorageMigrationState(version = 0)
        }
    }

    /** 执行从当前磁盘版本到 [targetVersion] 的链式迁移（幂等：版本已是最新时零写盘）。 */
    fun migrateToLatest(): StorageMigrationResult = synchronized(lock) {
        val state = when (val stateRead = readStateResult()) {
            AtomicReadResult.NotFound -> StorageMigrationState(version = 0)
            is AtomicReadResult.Loaded -> stateRead.value
            is AtomicReadResult.RecoveredFromBackup -> stateRead.value
            is AtomicReadResult.Corrupted -> {
                return@synchronized StorageMigrationResult.Failed(
                    errorCode = StorageErrorCode.DUAL_CORRUPTION,
                    fromVersion = -1,
                    targetVersion = targetVersion,
                    failedStep = "read_schema_version",
                    rolledBack = false,
                    message = "schema_version.json dual corruption prevents migration: ${stateRead.message}",
                    cause = stateRead.primaryError,
                )
            }
        }

        val currentVersion = state.version
        if (currentVersion == targetVersion) {
            return@synchronized StorageMigrationResult.UpToDate(currentVersion)
        }
        if (currentVersion > targetVersion) {
            return@synchronized StorageMigrationResult.Failed(
                errorCode = StorageErrorCode.MIGRATION_DOWNGRADE_UNSUPPORTED,
                fromVersion = currentVersion,
                targetVersion = targetVersion,
                failedStep = null,
                rolledBack = false,
                message = "Storage schema version $currentVersion is newer than supported target $targetVersion",
            )
        }

        val plan = buildStepPlan(currentVersion, targetVersion)
            ?: return@synchronized StorageMigrationResult.Failed(
                errorCode = StorageErrorCode.MIGRATION_STEP_FAILED,
                fromVersion = currentVersion,
                targetVersion = targetVersion,
                failedStep = null,
                rolledBack = false,
                message = "Broken migration chain from v$currentVersion to v$targetVersion",
            )

        val nowMs = clock()
        val affectedPaths = plan.flatMap { it.affectedPaths }.distinct()
        val snapshotDir = allocateSnapshotDir(currentVersion, targetVersion, nowMs)

        val snapshotEntries = try {
            createLightweightSnapshot(snapshotDir, affectedPaths)
        } catch (e: Exception) {
            if (e is CancellationException) throw e
            runCatching { snapshotDir.deleteRecursively() }
            val code = (e as? StorageMigrationException)?.errorCode ?: StorageErrorCode.MIGRATION_SNAPSHOT_FAILED
            return@synchronized StorageMigrationResult.Failed(
                errorCode = code,
                fromVersion = currentVersion,
                targetVersion = targetVersion,
                failedStep = null,
                rolledBack = false,
                message = "Failed to capture pre-migration snapshot: ${e.message ?: e::class.simpleName}",
                snapshotDir = null,
                cause = e,
            )
        }

        val appliedRecords = ArrayList<AppliedMigrationRecord>(plan.size)
        val appliedStepNames = ArrayList<String>(plan.size)

        for (step in plan) {
            try {
                val summary = step.migrate(
                    StorageMigrationContext(
                        layout = layout,
                        fromVersion = step.fromVersion,
                        toVersion = step.toVersion,
                        nowEpochMs = clock(),
                    ),
                )
                appliedRecords += AppliedMigrationRecord(
                    fromVersion = step.fromVersion,
                    toVersion = step.toVersion,
                    name = step.name,
                    appliedAtMs = clock(),
                    summary = summary,
                )
                appliedStepNames += step.name
            } catch (stepErr: Exception) {
                if (stepErr is CancellationException) throw stepErr
                val rollbackError = rollbackFromSnapshot(snapshotEntries)
                val stepCode = (stepErr as? StorageMigrationException)?.errorCode
                    ?: StorageErrorCode.MIGRATION_STEP_FAILED
                return@synchronized if (rollbackError == null) {
                    StorageMigrationResult.Failed(
                        errorCode = stepCode,
                        fromVersion = currentVersion,
                        targetVersion = targetVersion,
                        failedStep = step.name,
                        rolledBack = true,
                        message = "Migration step '${step.name}' (v${step.fromVersion}->v${step.toVersion}) failed and was rolled back: ${stepErr.message ?: stepErr::class.simpleName}",
                        snapshotDir = snapshotDir,
                        cause = stepErr,
                    )
                } else {
                    stepErr.addSuppressed(rollbackError)
                    StorageMigrationResult.Failed(
                        errorCode = StorageErrorCode.MIGRATION_ROLLBACK_FAILED,
                        fromVersion = currentVersion,
                        targetVersion = targetVersion,
                        failedStep = step.name,
                        rolledBack = false,
                        message = "Migration step '${step.name}' failed AND rollback failed: ${rollbackError.message ?: rollbackError::class.simpleName}",
                        snapshotDir = snapshotDir,
                        cause = stepErr,
                    )
                }
            }
        }

        val nextState = StorageMigrationState(
            version = targetVersion,
            updatedAtMs = clock(),
            appliedMigrations = state.appliedMigrations + appliedRecords,
        )
        val encoded = json.encodeToString(StorageMigrationState.serializer(), nextState)
        val writeRes = AtomicFileStore.writeTextAtomic(
            target = layout.storageVersionFile,
            content = encoded,
            maintainBackup = true,
            existingValidator = ::isValidStateJson,
        )
        if (!writeRes.ok) {
            val rollbackError = rollbackFromSnapshot(snapshotEntries)
            return@synchronized StorageMigrationResult.Failed(
                errorCode = if (rollbackError == null) {
                    writeRes.errorCode ?: StorageErrorCode.IO_WRITE_FAILED
                } else {
                    StorageErrorCode.MIGRATION_ROLLBACK_FAILED
                },
                fromVersion = currentVersion,
                targetVersion = targetVersion,
                failedStep = "commit_schema_version",
                rolledBack = rollbackError == null,
                message = "Failed to commit schema_version.json: ${writeRes.errorMessage}",
                snapshotDir = snapshotDir,
                cause = writeRes.cause,
            )
        }

        pruneOldSnapshots(protectedSnapshot = snapshotDir)
        StorageMigrationResult.Migrated(
            fromVersion = currentVersion,
            toVersion = targetVersion,
            appliedSteps = appliedStepNames,
            snapshotDir = snapshotDir,
        )
    }

    private fun readStateResult(): AtomicReadResult<StorageMigrationState> =
        AtomicFileStore.readText(
            primaryFile = layout.storageVersionFile,
            nowEpochMs = clock(),
            decoder = ::decodeValidState,
        )

    private fun decodeValidState(raw: String): StorageMigrationState {
        val state = json.decodeFromString(StorageMigrationState.serializer(), raw)
        require(state.version >= 0) { "Negative storage schema version: ${state.version}" }
        return state
    }

    private fun isValidStateJson(raw: String): Boolean =
        runCatching { decodeValidState(raw) }.isSuccess

    private fun buildStepPlan(fromVersion: Int, toVersion: Int): List<StorageMigrationStep>? {
        val byFrom = HashMap<Int, StorageMigrationStep>(steps.size)
        for (step in steps) {
            if (step.toVersion != step.fromVersion + 1) return null
            if (byFrom.put(step.fromVersion, step) != null) return null
        }
        val plan = ArrayList<StorageMigrationStep>()
        var cursor = fromVersion
        while (cursor < toVersion) {
            val next = byFrom[cursor] ?: return null
            plan += next
            cursor = next.toVersion
        }
        return plan
    }

    private fun allocateSnapshotDir(fromVersion: Int, toVersion: Int, nowMs: Long): File {
        val base = "v${fromVersion}_to_v${toVersion}_$nowMs"
        var dir = File(layout.migrationSnapshotsDir, base)
        var seq = 1
        while (dir.exists()) {
            dir = File(layout.migrationSnapshotsDir, "${base}_$seq")
            seq++
        }
        return dir
    }

    private fun createLightweightSnapshot(
        snapshotDir: File,
        affectedPaths: List<String>,
    ): List<SnapshotEntry> {
        val rootCanon = layout.externalRoot.canonicalFile
        if (!snapshotDir.exists() && !snapshotDir.mkdirs()) {
            throw IOException("Unable to create migration snapshot directory: ${snapshotDir.path}")
        }
        val entries = ArrayList<SnapshotEntry>(affectedPaths.size)
        for (rawRel in affectedPaths) {
            val safeRel = normalizeSafeRelativePath(rawRel)
            val target = File(rootCanon, safeRel).canonicalFile
            if (target != rootCanon && !target.path.startsWith(rootCanon.path + File.separator)) {
                throw StorageMigrationException(
                    errorCode = StorageErrorCode.PATH_UNSAFE,
                    message = "Affected migration path escapes storage root: $rawRel",
                )
            }
            val backup = File(snapshotDir, safeRel)
            val existed = target.exists()
            val isDir = target.isDirectory
            if (existed) {
                copyRecursively(target, backup)
            }
            entries += SnapshotEntry(
                relativePath = safeRel,
                targetFile = target,
                backupFile = backup,
                existedBefore = existed,
                wasDirectory = isDir,
            )
        }
        return entries
    }

    /**
     * 非破坏式回滚：先将快照完整拷贝到目标同级临时兄弟路径，核验成功后再将受损目标改名挪开并移入临时副本，
     * 避免“先删光原目录再拷贝失败”导致双输。
     */
    private fun rollbackFromSnapshot(entries: List<SnapshotEntry>): Throwable? {
        var firstError: Throwable? = null
        for (entry in entries.asReversed()) {
            try {
                if (!entry.existedBefore) {
                    if (entry.targetFile.exists() && !entry.targetFile.deleteRecursively()) {
                        throw IOException("Failed to remove newly created path during rollback: ${entry.targetFile.path}")
                    }
                    continue
                }
                val parent = entry.targetFile.parentFile
                    ?: throw IOException("Rollback target has no parent dir: ${entry.targetFile.path}")
                if (!parent.exists() && !parent.mkdirs()) {
                    throw IOException("Failed to create parent dir during rollback: ${parent.path}")
                }
                val nonce = System.nanoTime()
                val staged = File(parent, ".${entry.targetFile.name}.rollback_$nonce")
                val displaced = File(parent, ".${entry.targetFile.name}.failed_$nonce")
                try {
                    if (entry.backupFile.exists()) {
                        copyRecursively(entry.backupFile, staged)
                    } else if (entry.wasDirectory) {
                        if (!staged.mkdirs() && !staged.isDirectory) {
                            throw IOException("Failed to stage empty dir during rollback: ${staged.path}")
                        }
                    } else {
                        throw IOException("Snapshot backup missing for rollback: ${entry.backupFile.path}")
                    }
                    var movedAside = false
                    if (entry.targetFile.exists()) {
                        movePath(entry.targetFile, displaced)
                        movedAside = true
                    }
                    try {
                        movePath(staged, entry.targetFile)
                    } catch (swapErr: Exception) {
                        if (swapErr is CancellationException) throw swapErr
                        if (movedAside && displaced.exists() && !entry.targetFile.exists()) {
                            runCatching { movePath(displaced, entry.targetFile) }
                        }
                        throw swapErr
                    }
                    if (movedAside && displaced.exists()) {
                        runCatching { displaced.deleteRecursively() }
                    }
                } finally {
                    if (staged.exists()) {
                        runCatching { staged.deleteRecursively() }
                    }
                }
            } catch (e: Exception) {
                if (e is CancellationException) throw e
                if (firstError == null) firstError = e else firstError.addSuppressed(e)
            }
        }
        return firstError
    }

    private fun movePath(source: File, target: File) {
        try {
            Files.move(source.toPath(), target.toPath(), StandardCopyOption.ATOMIC_MOVE)
        } catch (_: AtomicMoveNotSupportedException) {
            Files.move(source.toPath(), target.toPath())
        }
    }

    private fun copyRecursively(source: File, destination: File) {
        if (source.isDirectory) {
            if (!destination.exists() && !destination.mkdirs()) {
                throw IOException("Failed to create directory during snapshot copy: ${destination.path}")
            }
            val children = source.listFiles()
                ?: throw IOException("Directory is unreadable during snapshot copy: ${source.path}")
            for (child in children) {
                copyRecursively(child, File(destination, child.name))
            }
        } else if (source.isFile) {
            val parent = destination.parentFile
            if (parent != null && !parent.exists() && !parent.mkdirs()) {
                throw IOException("Failed to create parent dir during snapshot copy: ${parent.path}")
            }
            Files.copy(source.toPath(), destination.toPath(), StandardCopyOption.REPLACE_EXISTING)
        }
    }

    private fun pruneOldSnapshots(protectedSnapshot: File) {
        if (maxRetainedSnapshots <= 0) return
        val dir = layout.migrationSnapshotsDir
        if (!dir.isDirectory) return
        val snapshots = dir.listFiles { f -> f.isDirectory }
            .orEmpty()
            .filterNot { AtomicFileStore.sameCanonicalPath(it, protectedSnapshot) }
            .sortedByDescending { it.lastModified() }
        val keepOthers = (maxRetainedSnapshots - 1).coerceAtLeast(0)
        if (snapshots.size <= keepOthers) return
        for (old in snapshots.drop(keepOthers)) {
            runCatching { old.deleteRecursively() }
        }
    }

    private fun normalizeSafeRelativePath(raw: String): String {
        val cleaned = raw.replace('\\', '/').trim().trim('/')
        if (cleaned.isEmpty() || cleaned.split('/').any { it == ".." || it == "." || it.isEmpty() }) {
            throw StorageMigrationException(
                errorCode = StorageErrorCode.PATH_UNSAFE,
                message = "Invalid relative migration path: '$raw'",
            )
        }
        val metaDir = AppStorageRegistry.DIR_STORAGE_META
        if (cleaned == metaDir || cleaned.startsWith("$metaDir/")) {
            throw StorageMigrationException(
                errorCode = StorageErrorCode.PATH_UNSAFE,
                message = "Migration affectedPaths must not include storage_meta itself: '$raw'",
            )
        }
        return cleaned
    }
}
