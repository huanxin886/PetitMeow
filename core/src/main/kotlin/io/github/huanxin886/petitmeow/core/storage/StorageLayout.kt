package io.github.huanxin886.petitmeow.core.storage

import java.io.File

/**
 * 全 App 用户数据路径单一常量注册表。
 *
 * 与 `AppFiles`、`PiInstaller`、`ConfigBackupService` 及各统计/校准/地图仓库共享同一路径约定，
 * 避免路径散落硬编码导致资源清理误删或备份遗漏。
 */
object AppStorageRegistry {
    const val DIR_LOG = "log"
    const val DIR_DEBUG = "debug"
    const val DIR_PI = "pi"
    const val DIR_FOCUS = "focus"
    const val DIR_MANUAL_SCREENSHOT = "manual"
    const val DIR_CRASH = "crash"
    const val DIR_PRIVILEGED_DEATH = "privileged_death"
    const val DIR_LOGCAT = "logcat"
    const val DIR_LOGCAT_CORE = "$DIR_LOGCAT/core"
    const val DIR_LOGCAT_APP = "$DIR_LOGCAT/app"

    const val DIR_FISHING_STATS = "fishing_stats"
    const val DIR_HARVEST_STATS = "harvest_stats"
    const val DIR_ACCOUNT_STATS = "account_stats"
    const val DIR_CUSTOM_SEQUENCES = "custom_sequences"
    const val DIR_STORAGE_META = "storage_meta"

    const val DIR_PI_OVERRIDES = "overrides"
    const val DIR_PI_HOTFIX = "hotfix"
    const val DIR_PI_MODEL_HOTFIX = "model-hotfix"
    const val DIR_PI_CACHE = "cache"
    const val DIR_PI_CACHE_ISLANDS = "cache/islands"
    const val FILE_NNAPI_PROBE_CACHE = "petit_nnapi_probe_cache.json"
    const val FILE_ACCOUNT_SALT = "account_salt.bin"
    const val FILE_ACCOUNT_INDEX = "account_index.json"
    const val FILE_HOURLY_STATS = "hourly_stats.json"
    const val FILE_FISHING_LEDGER = "ledger.json"
    const val FILE_HARVEST_LEDGER = "harvest_ledger.json"
    const val FILE_ALBUM_PROGRESS = "album_progress.json"
    const val FILE_CAST_CALIBRATION = "cast_calibration.json"
    const val FILE_USER_CONFIGURATION = "datastore/user_configuration.json"
    const val FILE_RUN_LOG_DB = "petit_runs.db"
    const val FILE_SCHEMA_VERSION = "schema_version.json"
    const val FILE_RESCUE_HISTORY = "rescue_history.json"

    /** PI 重装、增量同步与热替换期间严禁删除或覆写的 `<piRoot>` 根级条目。 */
    val PROTECTED_PI_ROOT_ENTRIES: Set<String> = setOf(
        DIR_PI_OVERRIDES,
        DIR_PI_HOTFIX,
        DIR_PI_MODEL_HOTFIX,
        DIR_PI_CACHE,
        FILE_ACCOUNT_SALT,
    )
}

/**
 * 基于 `(externalRoot, internalFilesDir)` 的具体磁盘目录布局解析器（纯 JVM，无 Android 依赖）。
 */
data class StorageLayout(
    val externalRoot: File,
    val internalFilesDir: File? = null,
) {
    val logDir: File get() = File(externalRoot, AppStorageRegistry.DIR_LOG)
    val debugDir: File get() = File(externalRoot, AppStorageRegistry.DIR_DEBUG)
    val focusDir: File get() = File(logDir, AppStorageRegistry.DIR_FOCUS)
    val manualScreenshotDir: File get() = File(logDir, AppStorageRegistry.DIR_MANUAL_SCREENSHOT)
    val crashDir: File get() = File(logDir, AppStorageRegistry.DIR_CRASH)
    val privilegedDeathDir: File get() = File(logDir, AppStorageRegistry.DIR_PRIVILEGED_DEATH)
    val runLogDbFile: File get() = File(logDir, AppStorageRegistry.FILE_RUN_LOG_DB)

    val piDir: File get() = File(externalRoot, AppStorageRegistry.DIR_PI)
    val piOverridesDir: File get() = File(piDir, AppStorageRegistry.DIR_PI_OVERRIDES)
    val piAccountSaltFile: File get() = File(piDir, AppStorageRegistry.FILE_ACCOUNT_SALT)
    val calibrationProfilesDir: File get() = File(piOverridesDir, "profiles")
    val calibrationImagesDir: File get() = File(piOverridesDir, "images")
    val castCalibrationFile: File get() = File(piOverridesDir, AppStorageRegistry.FILE_CAST_CALIBRATION)
    val blueprintsDir: File get() = File(piOverridesDir, "blueprints")
    val islandsCacheDir: File get() = File(piDir, AppStorageRegistry.DIR_PI_CACHE_ISLANDS)

    val legacyFishingStatsDir: File get() = File(externalRoot, AppStorageRegistry.DIR_FISHING_STATS)
    val legacyHarvestStatsDir: File get() = File(externalRoot, AppStorageRegistry.DIR_HARVEST_STATS)
    val accountStatsDir: File get() = File(externalRoot, AppStorageRegistry.DIR_ACCOUNT_STATS)
    val accountIndexFile: File get() = File(accountStatsDir, AppStorageRegistry.FILE_ACCOUNT_INDEX)
    val accountSaltFile: File get() = File(accountStatsDir, AppStorageRegistry.FILE_ACCOUNT_SALT)
    val defaultHourlyStatsFile: File get() = File(accountStatsDir, AppStorageRegistry.FILE_HOURLY_STATS)
    val defaultAlbumDir: File get() = File(accountStatsDir, "album_default")
    val accountsDir: File get() = File(accountStatsDir, "accounts")
    val unrecognizedAccountDir: File get() = File(accountsDir, "unrecognized")
    val rescueBackupsDir: File get() = File(accountStatsDir, "rescue_backups")

    val customSequencesDir: File get() = File(externalRoot, AppStorageRegistry.DIR_CUSTOM_SEQUENCES)

    val storageMetaDir: File get() = File(externalRoot, AppStorageRegistry.DIR_STORAGE_META)
    val storageVersionFile: File get() = File(storageMetaDir, AppStorageRegistry.FILE_SCHEMA_VERSION)
    val rescueHistoryFile: File get() = File(storageMetaDir, AppStorageRegistry.FILE_RESCUE_HISTORY)
    val migrationSnapshotsDir: File get() = File(storageMetaDir, "snapshots")

    val userConfigurationFile: File?
        get() = internalFilesDir?.let { File(it, AppStorageRegistry.FILE_USER_CONFIGURATION) }
}
