package io.github.huanxin886.petitmeow.core.storage

import io.github.huanxin886.petitmeow.core.logging.ErrorCodeMeta
import io.github.huanxin886.petitmeow.core.logging.ErrorRetryPolicy
import kotlinx.serialization.Serializable

/**
 * 全项目统一的存储与迁移稳定错误码（`STORAGE_*` 前缀，对齐 REFACTOR_BLUEPRINT 4.1 / 4.2）。
 *
 * 所有持久化 Store 与链式迁移器一律使用本表错误码上报结构化故障，严禁静默吞错或返回模糊布尔值。
 */
object StorageErrorCode {
    const val IO_WRITE_FAILED = "STORAGE_IO_WRITE_FAILED"
    const val BACKUP_MIRROR_FAILED = "STORAGE_BACKUP_MIRROR_FAILED"
    const val PRIMARY_CORRUPT_RECOVERED = "STORAGE_PRIMARY_CORRUPT_RECOVERED"
    const val DUAL_CORRUPTION = "STORAGE_DUAL_CORRUPTION"
    const val PATH_UNSAFE = "STORAGE_PATH_UNSAFE"
    const val MIGRATION_SNAPSHOT_FAILED = "STORAGE_MIGRATION_SNAPSHOT_FAILED"
    const val MIGRATION_STEP_FAILED = "STORAGE_MIGRATION_STEP_FAILED"
    const val MIGRATION_ROLLBACK_FAILED = "STORAGE_MIGRATION_ROLLBACK_FAILED"
    const val MIGRATION_DOWNGRADE_UNSUPPORTED = "STORAGE_MIGRATION_DOWNGRADE_UNSUPPORTED"
    const val LEGACY_RESCUE_FAILED = "STORAGE_LEGACY_RESCUE_FAILED"

    fun observabilityCatalogEntries(): List<ErrorCodeMeta> = listOf(
        ErrorCodeMeta(
            code = IO_WRITE_FAILED,
            stage = "storage",
            module = "storage",
            requiredEvidenceKeys = setOf("path"),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_storage_io_write_failed",
            nextActionKey = "obs_action_free_storage_or_export",
        ),
        ErrorCodeMeta(
            code = BACKUP_MIRROR_FAILED,
            stage = "storage",
            module = "storage",
            requiredEvidenceKeys = setOf("path"),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_storage_backup_mirror_failed",
            nextActionKey = "obs_action_free_storage_or_export",
        ),
        ErrorCodeMeta(
            code = PRIMARY_CORRUPT_RECOVERED,
            stage = "storage",
            module = "storage",
            requiredEvidenceKeys = setOf("path"),
            retryPolicy = ErrorRetryPolicy.DEGRADE_AND_CONTINUE,
            userHintKey = "obs_warn_storage_recovered_from_backup",
            nextActionKey = "obs_action_none",
        ),
        ErrorCodeMeta(
            code = DUAL_CORRUPTION,
            stage = "storage",
            module = "storage",
            requiredEvidenceKeys = setOf("path"),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_storage_dual_corruption",
            nextActionKey = "obs_action_export_diagnostics",
        ),
        ErrorCodeMeta(
            code = PATH_UNSAFE,
            stage = "storage",
            module = "storage",
            requiredEvidenceKeys = setOf("path"),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_storage_path_unsafe",
            nextActionKey = "obs_action_export_diagnostics",
        ),
        ErrorCodeMeta(
            code = MIGRATION_SNAPSHOT_FAILED,
            stage = "migration",
            module = "storage",
            requiredEvidenceKeys = setOf("fromVersion", "toVersion"),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_storage_migration_snapshot_failed",
            nextActionKey = "obs_action_free_storage_or_export",
        ),
        ErrorCodeMeta(
            code = MIGRATION_STEP_FAILED,
            stage = "migration",
            module = "storage",
            requiredEvidenceKeys = setOf("step"),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_storage_migration_step_failed",
            nextActionKey = "obs_action_export_diagnostics",
        ),
        ErrorCodeMeta(
            code = MIGRATION_ROLLBACK_FAILED,
            stage = "migration",
            module = "storage",
            requiredEvidenceKeys = setOf("step"),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_storage_migration_rollback_failed",
            nextActionKey = "obs_action_export_diagnostics",
        ),
        ErrorCodeMeta(
            code = MIGRATION_DOWNGRADE_UNSUPPORTED,
            stage = "migration",
            module = "storage",
            requiredEvidenceKeys = setOf("currentVersion", "targetVersion"),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_storage_migration_downgrade",
            nextActionKey = "obs_action_update_or_restart_agent",
        ),
        ErrorCodeMeta(
            code = LEGACY_RESCUE_FAILED,
            stage = "migration",
            module = "storage",
            requiredEvidenceKeys = setOf("source"),
            retryPolicy = ErrorRetryPolicy.DEGRADE_AND_CONTINUE,
            userHintKey = "obs_warn_storage_legacy_rescue_failed",
            nextActionKey = "obs_action_export_diagnostics",
        ),
    )
}

/** 供各 Store 暴露最近一次存储异常/恢复事件的结构化只读诊断载体。 */
@Serializable
data class StorageErrorInfo(
    val errorCode: String,
    val path: String,
    val message: String,
    val timestampMs: Long,
    val quarantinePath: String? = null,
    val backupQuarantinePath: String? = null,
)
