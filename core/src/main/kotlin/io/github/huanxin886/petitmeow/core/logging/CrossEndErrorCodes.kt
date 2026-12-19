package io.github.huanxin886.petitmeow.core.logging

/**
 * 跨端同源分级错误码目录（与 C++ `petit::ErrorCode` 一一对应）。
 *
 * 按领域前缀划分：`ENV_*`、`MODEL_*`、`PERCEPTION_*`、`GUARD_*`、`STORAGE_*`、`TASK_*`。
 * 常量均同步通过 [ObservabilityErrorCode] 暴露并注册进 [ObservabilityErrorCode.catalog]，
 * 保证 Android/Kotlin 与 Native C++ Agent 对同一异常发出完全一致的稳定错误码。
 */
object CrossEndErrorCodes {
    // 环境与运行时（ENV_*）
    const val ENV_RESOURCE_MISSING = "ENV_RESOURCE_MISSING"
    const val ENV_RUNTIME_UNAVAILABLE = "ENV_RUNTIME_UNAVAILABLE"

    // 模型加载与推理（MODEL_*）
    const val MODEL_FILE_MISSING = "MODEL_FILE_MISSING"
    const val MODEL_LOAD_FAILED = "MODEL_LOAD_FAILED"
    const val MODEL_SHAPE_MISMATCH = "MODEL_SHAPE_MISMATCH"
    const val MODEL_INFER_FAILED = "MODEL_INFER_FAILED"
    const val MODEL_INFER_SLOW = "MODEL_INFER_SLOW"
    const val MODEL_EP_FALLBACK = "MODEL_EP_FALLBACK"
    const val MODEL_EP_CIRCUIT_OPEN = "MODEL_EP_CIRCUIT_OPEN"

    // 感知、画面与 OCR（PERCEPTION_*）
    const val PERCEPTION_EMPTY_FRAME = "PERCEPTION_EMPTY_FRAME"
    const val PERCEPTION_STALE_FRAME = "PERCEPTION_STALE_FRAME"
    const val PERCEPTION_OCR_FAILED = "PERCEPTION_OCR_FAILED"

    // 安全守卫与业务前置保护（GUARD_*）
    const val GUARD_NETWORK_CIRCUIT_OPEN = "GUARD_NETWORK_CIRCUIT_OPEN"
    const val GUARD_PAYMENT_RISK_BLOCKED = "GUARD_PAYMENT_RISK_BLOCKED"
    const val GUARD_OVERLAY_TIMEOUT = "GUARD_OVERLAY_TIMEOUT"
    const val GUARD_EAT_BLOCKED = "GUARD_EAT_BLOCKED"
    const val GUARD_TOOL_BROKEN = "GUARD_TOOL_BROKEN"
    const val GUARD_BAIT_EXHAUSTED = "GUARD_BAIT_EXHAUSTED"

    // C++ 通用存储 I/O 错误码（与 M0 细粒度 STORAGE_* 互补）
    const val STORAGE_IO_FAILED = "STORAGE_IO_FAILED"

    // 任务执行与调度（TASK_*）
    const val TASK_INVALID_CONFIG = "TASK_INVALID_CONFIG"
    const val TASK_TIMEOUT = "TASK_TIMEOUT"
    const val TASK_CANCELLED = "TASK_CANCELLED"
    const val TASK_PRECONDITION_FAILED = "TASK_PRECONDITION_FAILED"
    const val TASK_INTERNAL_ERROR = "TASK_INTERNAL_ERROR"

    /** 返回全部跨端同源错误码元数据，供 [ObservabilityErrorCode.catalog] 合并注册。 */
    fun observabilityCatalogEntries(): List<ErrorCodeMeta> = listOf(
        ErrorCodeMeta(
            code = ENV_RESOURCE_MISSING,
            stage = "env",
            module = "env",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_env_resource_missing",
            nextActionKey = "obs_action_reinstall_pi_resources",
        ),
        ErrorCodeMeta(
            code = ENV_RUNTIME_UNAVAILABLE,
            stage = "env",
            module = "env",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_env_runtime_unavailable",
            nextActionKey = "obs_action_restart_run",
        ),
        ErrorCodeMeta(
            code = MODEL_FILE_MISSING,
            stage = "model",
            module = "model",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_model_file_missing",
            nextActionKey = "obs_action_reinstall_pi_resources",
        ),
        ErrorCodeMeta(
            code = MODEL_LOAD_FAILED,
            stage = "model",
            module = "model",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_model_load_failed",
            nextActionKey = "obs_action_restart_run",
        ),
        ErrorCodeMeta(
            code = MODEL_SHAPE_MISMATCH,
            stage = "model",
            module = "model",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_model_shape_mismatch",
            nextActionKey = "obs_action_reinstall_pi_resources",
        ),
        ErrorCodeMeta(
            code = MODEL_INFER_FAILED,
            stage = "model",
            module = "model",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_model_infer_failed",
            nextActionKey = "obs_action_export_local_diagnostics",
        ),
        ErrorCodeMeta(
            code = MODEL_INFER_SLOW,
            stage = "model",
            module = "model",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.DEGRADE_AND_CONTINUE,
            userHintKey = "obs_warn_model_infer_slow",
            nextActionKey = "obs_action_none",
        ),
        ErrorCodeMeta(
            code = MODEL_EP_FALLBACK,
            stage = "model",
            module = "model",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.DEGRADE_AND_CONTINUE,
            userHintKey = "obs_warn_model_ep_fallback",
            nextActionKey = "obs_action_none",
        ),
        ErrorCodeMeta(
            code = MODEL_EP_CIRCUIT_OPEN,
            stage = "model",
            module = "model",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.DEGRADE_AND_CONTINUE,
            userHintKey = "obs_warn_model_ep_circuit_open",
            nextActionKey = "obs_action_none",
        ),
        ErrorCodeMeta(
            code = PERCEPTION_EMPTY_FRAME,
            stage = "perception",
            module = "perception",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_perception_empty_frame",
            nextActionKey = "obs_action_try_foreground_mode",
        ),
        ErrorCodeMeta(
            code = PERCEPTION_STALE_FRAME,
            stage = "perception",
            module = "perception",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_perception_stale_frame",
            nextActionKey = "obs_action_try_foreground_mode",
        ),
        ErrorCodeMeta(
            code = PERCEPTION_OCR_FAILED,
            stage = "perception",
            module = "perception",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_perception_ocr_failed",
            nextActionKey = "obs_action_export_local_diagnostics",
        ),
        ErrorCodeMeta(
            code = GUARD_NETWORK_CIRCUIT_OPEN,
            stage = "guard",
            module = "guard",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_guard_network_circuit_open",
            nextActionKey = "obs_action_check_network",
        ),
        ErrorCodeMeta(
            code = GUARD_PAYMENT_RISK_BLOCKED,
            stage = "guard",
            module = "guard",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_guard_payment_risk_blocked",
            nextActionKey = "obs_action_handle_payment_manually",
        ),
        ErrorCodeMeta(
            code = GUARD_OVERLAY_TIMEOUT,
            stage = "guard",
            module = "guard",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_guard_overlay_timeout",
            nextActionKey = "obs_action_restart_run",
        ),
        ErrorCodeMeta(
            code = GUARD_EAT_BLOCKED,
            stage = "guard",
            module = "guard",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_guard_eat_blocked",
            nextActionKey = "obs_action_check_food_inventory",
        ),
        ErrorCodeMeta(
            code = GUARD_TOOL_BROKEN,
            stage = "guard",
            module = "guard",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_guard_tool_broken",
            nextActionKey = "obs_action_repair_tool",
        ),
        ErrorCodeMeta(
            code = GUARD_BAIT_EXHAUSTED,
            stage = "guard",
            module = "guard",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_guard_bait_exhausted",
            nextActionKey = "obs_action_restock_bait",
        ),
        ErrorCodeMeta(
            code = STORAGE_IO_FAILED,
            stage = "storage",
            module = "storage",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_storage_io_failed",
            nextActionKey = "obs_action_check_storage_space",
        ),
        ErrorCodeMeta(
            code = TASK_INVALID_CONFIG,
            stage = "task",
            module = "task",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_task_invalid_config",
            nextActionKey = "obs_action_check_task_config",
        ),
        ErrorCodeMeta(
            code = TASK_TIMEOUT,
            stage = "task",
            module = "task",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_task_timeout",
            nextActionKey = "obs_action_restart_run",
        ),
        ErrorCodeMeta(
            code = TASK_CANCELLED,
            stage = "task",
            module = "task",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_info_task_cancelled",
            nextActionKey = "obs_action_none",
        ),
        ErrorCodeMeta(
            code = TASK_PRECONDITION_FAILED,
            stage = "task",
            module = "task",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_task_precondition_failed",
            nextActionKey = "obs_action_check_task_precondition",
        ),
        ErrorCodeMeta(
            code = TASK_INTERNAL_ERROR,
            stage = "task",
            module = "task",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_task_internal_error",
            nextActionKey = "obs_action_export_local_diagnostics",
        ),
    )
}
