package io.github.huanxin886.petitmeow.core.logging

import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import kotlinx.serialization.EncodeDefault
import kotlinx.serialization.ExperimentalSerializationApi
import kotlinx.serialization.Serializable

/** 统一运行日志与诊断事件 schema 版本（v1 为旧版 `run_logs` 与历史 JSONL，v2 为全量关联结构化事件）。 */
const val OBSERVABILITY_SCHEMA_VERSION: Int = 2
const val LEGACY_SCHEMA_VERSION: Int = 1
const val OBSERVABILITY_UNKNOWN: String = "unknown"

/** 语言无关的事件结局枚举；缺失/历史不可判定必须记 [UNKNOWN]，不得推断成功或写 0。 */
@Serializable
enum class EventOutcome {
    PLANNED,
    STARTED,
    RUNNING,
    SUCCEEDED,
    FAILED,
    CANCELLED,
    BLOCKED,
    SKIPPED,
    NOT_RUN,
    INTERRUPTED,
    RECOVERED,
    DEGRADED,
    UNKNOWN,
}

/**
 * 停止触发来源；与 Runner 控制面 `StopOrigin` 一一对应，另补充冷启未闭合会话恢复 [SYSTEM_INTERRUPTED]。
 *
 * 业务失败触发的 `PostStop` 必须保持 [BUSINESS_FAILURE]，不得被后续取消信号改写为 [USER_CANCEL]。
 */
@Serializable
enum class StopSource {
    NONE,
    USER_CANCEL,
    BUSINESS_FAILURE,
    DISPLAY_INVALID,
    TIMEOUT,
    WATCHDOG,
    REMOTE_GONE,
    SYSTEM_INTERRUPTED,
}

/** 稳定错误码对应的默认处置/重试策略。 */
@Serializable
enum class ErrorRetryPolicy {
    NO_RETRY,
    LIMITED_RETRY,
    USER_ACTION_REQUIRED,
    DEGRADE_AND_CONTINUE,
}

/** 单个稳定错误码的元数据维护点：触发模块、必填证据键、重试策略与本地化资源键（不含界面中文文案）。 */
@Serializable
data class ErrorCodeMeta(
    val code: String,
    val stage: String,
    val module: String,
    val requiredEvidenceKeys: Set<String>,
    val retryPolicy: ErrorRetryPolicy,
    val userHintKey: String,
    val nextActionKey: String,
)

/** 错误码解析结果；未知码不吞不抛，保留原码、所属模块与可用证据。 */
@Serializable
data class ErrorCodeDescriptor(
    val code: String,
    val known: Boolean,
    val stage: String,
    val module: String,
    val retryPolicy: ErrorRetryPolicy,
    val userHintKey: String,
    val nextActionKey: String,
    val missingRequiredEvidence: Set<String> = emptySet(),
    val evidence: Map<String, String> = emptyMap(),
)

/**
 * 全项目统一稳定错误码总表（对齐 RUN_OBSERVABILITY.md、A-01、D-01、I-01）。
 *
 * 代码只发稳定错误码与事实证据，界面层按 [ErrorCodeMeta.userHintKey] / [ErrorCodeMeta.nextActionKey] 渲染本地化文案。
 */
object ObservabilityErrorCode {
    // 授权与服务绑定（AUTH-01）
    const val AUTH_BINDER_PENDING = "AUTH_BINDER_PENDING"
    const val AUTH_DENIED = "AUTH_DENIED"
    const val AUTH_CALLBACK_TIMEOUT = "AUTH_CALLBACK_TIMEOUT"
    const val AUTH_REQUEST_ERROR = "AUTH_REQUEST_ERROR"
    const val AUTH_BACKEND_UNAVAILABLE = "AUTH_BACKEND_UNAVAILABLE"
    const val SERVICE_BIND_DENIED = "SERVICE_BIND_DENIED"
    const val SERVICE_BIND_TIMEOUT = "SERVICE_BIND_TIMEOUT"
    const val SERVICE_BIND_ERROR = "SERVICE_BIND_ERROR"
    const val SERVICE_BINDER_DIED = "SERVICE_BINDER_DIED"

    // PI 资源与日志路径（PI-01）
    const val PI_ROOT_UNAVAILABLE = "PI_ROOT_UNAVAILABLE"
    const val PI_ENTRY_UNREADABLE = "PI_ENTRY_UNREADABLE"
    const val LOG_DIR_UNWRITABLE = "LOG_DIR_UNWRITABLE"

    // 显示、窗口、采集与帧健康（RES-01 / VD-01 / VD-02）
    const val DISPLAY_CREATE_FAILED = "DISPLAY_CREATE_FAILED"
    const val DISPLAY_GENERATION_STALE = "DISPLAY_GENERATION_STALE"
    const val DISPLAY_CONFIG_MISMATCH = "DISPLAY_CONFIG_MISMATCH"
    const val DISPLAY_TARGET_MISMATCH = "DISPLAY_TARGET_MISMATCH"
    const val DISPLAY_RESOLUTION_INVALID = "DISPLAY_RESOLUTION_INVALID"
    const val CAPTURE_STALE = "CAPTURE_STALE"
    const val FRAME_WHITE_PERSISTENT = "FRAME_WHITE_PERSISTENT"
    const val TOUCH_MAPPING_UNVERIFIED = "TOUCH_MAPPING_UNVERIFIED"
    const val IME_POLICY_UNTRUSTED_SKIPPED = "IME_POLICY_UNTRUSTED_SKIPPED"

    // 进游就绪与派发控制（RUN-01）
    const val WORLD_HUD_TIMEOUT = "WORLD_HUD_TIMEOUT"
    const val DEPENDENCY_NOT_READY = "DEPENDENCY_NOT_READY"
    const val RESULT_MISSING = "RESULT_MISSING"
    const val RUNNER_FRAMEWORK_FAILED = "RUNNER_FRAMEWORK_FAILED"
    const val USER_CANCELLED = "USER_CANCELLED"
    const val PROCESS_INTERRUPTED = "PROCESS_INTERRUPTED"

    // 巡逻与自定义动作
    const val PATROL_INLAND_EXIT = "PATROL_INLAND_EXIT"
    const val PATROL_PIER_ENTRY = "PATROL_PIER_ENTRY"
    const val PATROL_LOCATION_UNVERIFIED = "PATROL_LOCATION_UNVERIFIED"
    const val OCR_NOT_FOUND = "OCR_NOT_FOUND"
    const val OCR_AMBIGUOUS = "OCR_AMBIGUOUS"

    // 日志降级与脱敏
    const val LOG_STORE_DEGRADED = "LOG_STORE_DEGRADED"
    const val SCREENSHOT_REDACTION_FAILED = "SCREENSHOT_REDACTION_FAILED"

    // 统一存储与链式迁移（M0）
    const val STORAGE_IO_WRITE_FAILED = StorageErrorCode.IO_WRITE_FAILED
    const val STORAGE_BACKUP_MIRROR_FAILED = StorageErrorCode.BACKUP_MIRROR_FAILED
    const val STORAGE_PRIMARY_CORRUPT_RECOVERED = StorageErrorCode.PRIMARY_CORRUPT_RECOVERED
    const val STORAGE_DUAL_CORRUPTION = StorageErrorCode.DUAL_CORRUPTION
    const val STORAGE_MIGRATION_SNAPSHOT_FAILED = StorageErrorCode.MIGRATION_SNAPSHOT_FAILED
    const val STORAGE_MIGRATION_STEP_FAILED = StorageErrorCode.MIGRATION_STEP_FAILED
    const val STORAGE_MIGRATION_ROLLBACK_FAILED = StorageErrorCode.MIGRATION_ROLLBACK_FAILED
    const val STORAGE_MIGRATION_DOWNGRADE_UNSUPPORTED = StorageErrorCode.MIGRATION_DOWNGRADE_UNSUPPORTED
    const val STORAGE_LEGACY_RESCUE_FAILED = StorageErrorCode.LEGACY_RESCUE_FAILED
    const val STORAGE_PATH_UNSAFE = StorageErrorCode.PATH_UNSAFE
    const val STORAGE_IO_FAILED = CrossEndErrorCodes.STORAGE_IO_FAILED

    // 跨端同源分级错误码（M1：对齐 C++ petit::ErrorCode）
    const val ENV_RESOURCE_MISSING = CrossEndErrorCodes.ENV_RESOURCE_MISSING
    const val ENV_RUNTIME_UNAVAILABLE = CrossEndErrorCodes.ENV_RUNTIME_UNAVAILABLE
    const val MODEL_FILE_MISSING = CrossEndErrorCodes.MODEL_FILE_MISSING
    const val MODEL_LOAD_FAILED = CrossEndErrorCodes.MODEL_LOAD_FAILED
    const val MODEL_SHAPE_MISMATCH = CrossEndErrorCodes.MODEL_SHAPE_MISMATCH
    const val MODEL_INFER_FAILED = CrossEndErrorCodes.MODEL_INFER_FAILED
    const val MODEL_INFER_SLOW = CrossEndErrorCodes.MODEL_INFER_SLOW
    const val MODEL_EP_FALLBACK = CrossEndErrorCodes.MODEL_EP_FALLBACK
    const val MODEL_EP_CIRCUIT_OPEN = CrossEndErrorCodes.MODEL_EP_CIRCUIT_OPEN
    const val PERCEPTION_EMPTY_FRAME = CrossEndErrorCodes.PERCEPTION_EMPTY_FRAME
    const val PERCEPTION_STALE_FRAME = CrossEndErrorCodes.PERCEPTION_STALE_FRAME
    const val PERCEPTION_OCR_FAILED = CrossEndErrorCodes.PERCEPTION_OCR_FAILED
    const val GUARD_NETWORK_CIRCUIT_OPEN = CrossEndErrorCodes.GUARD_NETWORK_CIRCUIT_OPEN
    const val GUARD_PAYMENT_RISK_BLOCKED = CrossEndErrorCodes.GUARD_PAYMENT_RISK_BLOCKED
    const val GUARD_OVERLAY_TIMEOUT = CrossEndErrorCodes.GUARD_OVERLAY_TIMEOUT
    const val GUARD_EAT_BLOCKED = CrossEndErrorCodes.GUARD_EAT_BLOCKED
    const val GUARD_TOOL_BROKEN = CrossEndErrorCodes.GUARD_TOOL_BROKEN
    const val GUARD_BAIT_EXHAUSTED = CrossEndErrorCodes.GUARD_BAIT_EXHAUSTED
    const val TASK_INVALID_CONFIG = CrossEndErrorCodes.TASK_INVALID_CONFIG
    const val TASK_TIMEOUT = CrossEndErrorCodes.TASK_TIMEOUT
    const val TASK_CANCELLED = CrossEndErrorCodes.TASK_CANCELLED
    const val TASK_PRECONDITION_FAILED = CrossEndErrorCodes.TASK_PRECONDITION_FAILED
    const val TASK_INTERNAL_ERROR = CrossEndErrorCodes.TASK_INTERNAL_ERROR

    val catalog: Map<String, ErrorCodeMeta> = listOf(
        ErrorCodeMeta(
            code = AUTH_BINDER_PENDING,
            stage = "auth",
            module = "access",
            requiredEvidenceKeys = setOf("backend", "binderPing"),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_auth_binder_pending",
            nextActionKey = "obs_action_open_shizuku_manager",
        ),
        ErrorCodeMeta(
            code = AUTH_DENIED,
            stage = "auth",
            module = "access",
            requiredEvidenceKeys = setOf("backend"),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_auth_denied",
            nextActionKey = "obs_action_retry_auth",
        ),
        ErrorCodeMeta(
            code = AUTH_CALLBACK_TIMEOUT,
            stage = "auth",
            module = "access",
            requiredEvidenceKeys = setOf("attemptId", "recheckGranted"),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_auth_callback_timeout",
            nextActionKey = "obs_action_recheck_auth",
        ),
        ErrorCodeMeta(
            code = AUTH_REQUEST_ERROR,
            stage = "auth",
            module = "access",
            requiredEvidenceKeys = setOf("backend"),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_auth_request_error",
            nextActionKey = "obs_action_retry_auth",
        ),
        ErrorCodeMeta(
            code = AUTH_BACKEND_UNAVAILABLE,
            stage = "auth",
            module = "access",
            requiredEvidenceKeys = setOf("backend"),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_auth_backend_unavailable",
            nextActionKey = "obs_action_switch_backend",
        ),
        ErrorCodeMeta(
            code = SERVICE_BIND_DENIED,
            stage = "service_bind",
            module = "access",
            requiredEvidenceKeys = setOf("backend"),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_service_bind_denied",
            nextActionKey = "obs_action_retry_auth",
        ),
        ErrorCodeMeta(
            code = SERVICE_BIND_TIMEOUT,
            stage = "service_bind",
            module = "access",
            requiredEvidenceKeys = setOf("backend"),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_service_bind_timeout",
            nextActionKey = "obs_action_restart_privileged_service",
        ),
        ErrorCodeMeta(
            code = SERVICE_BIND_ERROR,
            stage = "service_bind",
            module = "access",
            requiredEvidenceKeys = setOf("backend"),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_service_bind_error",
            nextActionKey = "obs_action_restart_privileged_service",
        ),
        ErrorCodeMeta(
            code = SERVICE_BINDER_DIED,
            stage = "service_bind",
            module = "access",
            requiredEvidenceKeys = setOf("backend"),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_service_binder_died",
            nextActionKey = "obs_action_restart_privileged_service",
        ),
        ErrorCodeMeta(
            code = PI_ROOT_UNAVAILABLE,
            stage = "setup",
            module = "access",
            requiredEvidenceKeys = setOf("remoteErrno", "remoteUserRole"),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_pi_root_unavailable",
            nextActionKey = "obs_action_check_pi_directory",
        ),
        ErrorCodeMeta(
            code = PI_ENTRY_UNREADABLE,
            stage = "setup",
            module = "access",
            requiredEvidenceKeys = setOf("remoteErrno", "entryReadable"),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_pi_entry_unreadable",
            nextActionKey = "obs_action_reinstall_pi_resources",
        ),
        ErrorCodeMeta(
            code = LOG_DIR_UNWRITABLE,
            stage = "setup",
            module = "access",
            requiredEvidenceKeys = setOf("logDirWritable"),
            retryPolicy = ErrorRetryPolicy.DEGRADE_AND_CONTINUE,
            userHintKey = "obs_err_log_dir_unwritable",
            nextActionKey = "obs_action_export_local_diagnostics",
        ),
        ErrorCodeMeta(
            code = DISPLAY_CREATE_FAILED,
            stage = "display",
            module = "display",
            requiredEvidenceKeys = setOf("requestedSize"),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_display_create_failed",
            nextActionKey = "obs_action_try_foreground_mode",
        ),
        ErrorCodeMeta(
            code = DISPLAY_GENERATION_STALE,
            stage = "display",
            module = "display",
            requiredEvidenceKeys = setOf("expectedGeneration", "actualGeneration"),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_display_generation_stale",
            nextActionKey = "obs_action_restart_run",
        ),
        ErrorCodeMeta(
            code = DISPLAY_CONFIG_MISMATCH,
            stage = "display",
            module = "display",
            requiredEvidenceKeys = setOf("requestedSize", "actualSize"),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_display_config_mismatch",
            nextActionKey = "obs_action_check_resolution_settings",
        ),
        ErrorCodeMeta(
            code = DISPLAY_TARGET_MISMATCH,
            stage = "display",
            module = "display",
            requiredEvidenceKeys = setOf("expectedDisplayId", "actualDisplayId"),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_display_target_mismatch",
            nextActionKey = "obs_action_relaunch_on_target_display",
        ),
        ErrorCodeMeta(
            code = DISPLAY_RESOLUTION_INVALID,
            stage = "display",
            module = "display",
            requiredEvidenceKeys = setOf("requestedSize"),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_display_resolution_invalid",
            nextActionKey = "obs_action_check_resolution_settings",
        ),
        ErrorCodeMeta(
            code = CAPTURE_STALE,
            stage = "capture",
            module = "display",
            requiredEvidenceKeys = setOf("frameId", "ageMs"),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_capture_stale",
            nextActionKey = "obs_action_try_foreground_mode",
        ),
        ErrorCodeMeta(
            code = FRAME_WHITE_PERSISTENT,
            stage = "capture",
            module = "display",
            requiredEvidenceKeys = setOf("newFrameCount", "durationMs"),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_frame_white_persistent",
            nextActionKey = "obs_action_try_foreground_mode",
        ),
        ErrorCodeMeta(
            code = TOUCH_MAPPING_UNVERIFIED,
            stage = "display",
            module = "display",
            requiredEvidenceKeys = setOf("inputSpace"),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_touch_mapping_unverified",
            nextActionKey = "obs_action_check_resolution_settings",
        ),
        ErrorCodeMeta(
            code = IME_POLICY_UNTRUSTED_SKIPPED,
            stage = "display",
            module = "display",
            requiredEvidenceKeys = setOf("displayId"),
            retryPolicy = ErrorRetryPolicy.DEGRADE_AND_CONTINUE,
            userHintKey = "obs_warn_ime_policy_skipped",
            nextActionKey = "obs_action_none",
        ),
        ErrorCodeMeta(
            code = WORLD_HUD_TIMEOUT,
            stage = "world_ready",
            module = "runner",
            requiredEvidenceKeys = setOf("framework", "hudConfirmed", "timeoutMs"),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_world_hud_timeout",
            nextActionKey = "obs_action_try_foreground_start",
        ),
        ErrorCodeMeta(
            code = DEPENDENCY_NOT_READY,
            stage = "dispatch",
            module = "runner",
            requiredEvidenceKeys = setOf("causeEventId"),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_dependency_not_ready",
            nextActionKey = "obs_action_inspect_primary_failure",
        ),
        ErrorCodeMeta(
            code = RESULT_MISSING,
            stage = "dispatch",
            module = "runner",
            requiredEvidenceKeys = setOf("framework"),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_result_missing",
            nextActionKey = "obs_action_update_or_restart_agent",
        ),
        ErrorCodeMeta(
            code = RUNNER_FRAMEWORK_FAILED,
            stage = "dispatch",
            module = "runner",
            requiredEvidenceKeys = setOf("framework"),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_framework_failed",
            nextActionKey = "obs_action_export_diagnostics",
        ),
        ErrorCodeMeta(
            code = USER_CANCELLED,
            stage = "session",
            module = "runner",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_info_user_cancelled",
            nextActionKey = "obs_action_none",
        ),
        ErrorCodeMeta(
            code = PROCESS_INTERRUPTED,
            stage = "session",
            module = "logging",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_process_interrupted",
            nextActionKey = "obs_action_restart_run",
        ),
        ErrorCodeMeta(
            code = PATROL_INLAND_EXIT,
            stage = "patrol",
            module = "patrol",
            requiredEvidenceKeys = setOf("lap"),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_patrol_inland_exit",
            nextActionKey = "obs_action_export_diagnostics",
        ),
        ErrorCodeMeta(
            code = PATROL_PIER_ENTRY,
            stage = "patrol",
            module = "patrol",
            requiredEvidenceKeys = setOf("lap"),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_patrol_pier_entry",
            nextActionKey = "obs_action_export_diagnostics",
        ),
        ErrorCodeMeta(
            code = PATROL_LOCATION_UNVERIFIED,
            stage = "patrol",
            module = "patrol",
            requiredEvidenceKeys = setOf("lap"),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_patrol_location_unverified",
            nextActionKey = "obs_action_export_diagnostics",
        ),
        ErrorCodeMeta(
            code = OCR_NOT_FOUND,
            stage = "custom_action",
            module = "action",
            requiredEvidenceKeys = setOf("candidateCount", "actualInjections"),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_ocr_not_found",
            nextActionKey = "obs_action_check_ocr_step",
        ),
        ErrorCodeMeta(
            code = OCR_AMBIGUOUS,
            stage = "custom_action",
            module = "action",
            requiredEvidenceKeys = setOf("candidateCount", "actualInjections"),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_ocr_ambiguous",
            nextActionKey = "obs_action_narrow_ocr_roi",
        ),
        ErrorCodeMeta(
            code = LOG_STORE_DEGRADED,
            stage = "logging",
            module = "logging",
            requiredEvidenceKeys = setOf("reason"),
            retryPolicy = ErrorRetryPolicy.DEGRADE_AND_CONTINUE,
            userHintKey = "obs_warn_diagnostics_incomplete",
            nextActionKey = "obs_action_free_storage_or_export",
        ),
        ErrorCodeMeta(
            code = SCREENSHOT_REDACTION_FAILED,
            stage = "export",
            module = "logging",
            requiredEvidenceKeys = setOf("file"),
            retryPolicy = ErrorRetryPolicy.DEGRADE_AND_CONTINUE,
            userHintKey = "obs_warn_screenshot_omitted",
            nextActionKey = "obs_action_none",
        ),
    ).plus(StorageErrorCode.observabilityCatalogEntries())
        .plus(CrossEndErrorCodes.observabilityCatalogEntries())
        .associateBy { it.code }

    fun lookup(code: String?): ErrorCodeMeta? =
        code?.trim()?.takeIf { it.isNotEmpty() }?.let { catalog[it] }

    /**
     * 解析已知或未知错误码。未知码保留原码与模块名，供 UI/导出如实呈现，绝不折叠成空或误判成功。
     */
    fun describe(
        code: String?,
        moduleHint: String? = null,
        stageHint: String? = null,
        evidence: Map<String, String> = emptyMap(),
    ): ErrorCodeDescriptor {
        val raw = code?.trim()?.takeIf { it.isNotEmpty() } ?: OBSERVABILITY_UNKNOWN
        val meta = catalog[raw]
        if (meta != null) {
            val missing = meta.requiredEvidenceKeys.filterNot { k ->
                val v = evidence[k]
                !v.isNullOrBlank()
            }.toSet()
            return ErrorCodeDescriptor(
                code = meta.code,
                known = true,
                stage = meta.stage,
                module = meta.module,
                retryPolicy = meta.retryPolicy,
                userHintKey = meta.userHintKey,
                nextActionKey = meta.nextActionKey,
                missingRequiredEvidence = missing,
                evidence = evidence,
            )
        }
        return ErrorCodeDescriptor(
            code = raw,
            known = false,
            stage = stageHint?.takeIf { it.isNotBlank() } ?: OBSERVABILITY_UNKNOWN,
            module = moduleHint?.takeIf { it.isNotBlank() } ?: OBSERVABILITY_UNKNOWN,
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_unknown",
            nextActionKey = "obs_action_export_diagnostics",
            missingRequiredEvidence = emptySet(),
            evidence = evidence,
        )
    }

    /** 仅日志目录不可写属于可降级条件，绝不可归类为 PI 初始化阻断失败。 */
    fun isDegradableOnly(code: String?): Boolean =
        lookup(code)?.retryPolicy == ErrorRetryPolicy.DEGRADE_AND_CONTINUE
}

/**
 * 统一结构化观测事件（对齐 RUN_OBSERVABILITY.md §2.2）。
 *
 * 约定：
 * - 无任务阶段（如授权/启动诊断）时 [executionId] 为 `null`；
 * - 缺失或历史未采集的数值字段统一为 `null`（绝不写 `0` 冒充已测量）；
 * - 跨进程排序禁止仅凭墙钟 [wallTime]，须结合 [source] + [sourceSeq] 与主进程接收序号 [seq]；
 * - [critical] 为 true 的事件（终态/首因/停止/授权失败）在队列过载时走可靠通路，不得被采样指标挤丢。
 */
@OptIn(ExperimentalSerializationApi::class)
@Serializable
data class StructuredLogEvent(
    @EncodeDefault(EncodeDefault.Mode.ALWAYS)
    val schemaVersion: Int = OBSERVABILITY_SCHEMA_VERSION,
    val appSessionId: String,
    val attemptId: String? = null,
    val executionId: String? = null,
    val taskInstanceId: String? = null,
    val taskAttempt: Int? = null,
    val stepId: String? = null,
    val eventId: String,
    val seq: Long? = null,
    val source: String,
    val sourceSeq: Long? = null,
    val wallTime: String,
    val wallTimeEpochMs: Long? = null,
    val elapsedMs: Long? = null,
    val durationMs: Long? = null,
    val stage: String,
    val event: String,
    val outcome: EventOutcome? = null,
    val errorCode: String? = null,
    val causeEventId: String? = null,
    val displayId: Int? = null,
    val displayGeneration: Long? = null,
    val frameId: Long? = null,
    val configHash: String? = null,
    val evidence: Map<String, String> = emptyMap(),
    val retryCount: Int? = null,
    val repeatCount: Int? = null,
    val nextAction: String? = null,
    val critical: Boolean = false,
    val late: Boolean = false,
) {
    /** 返回有效的热路径聚合重复次数（仅 `> 1` 时有意义，兼容直传字段与 `evidence["repeat_count"]`）。 */
    fun effectiveRepeatCount(): Int? =
        repeatCount?.takeIf { it > 1 } ?: evidence["repeat_count"]?.toIntOrNull()?.takeIf { it > 1 }

    companion object {
        /** 兼容旧版 payload 默认值：`displayGeneration <= 0` 或 `dpi <= 0` 视为未提供，转为 null。 */
        fun positiveOrNull(value: Long?): Long? = value?.takeIf { it > 0L }

        fun positiveOrNull(value: Int?): Int? = value?.takeIf { it > 0 }

        /** `displayId = 0` 为 Android 主屏合法值，仅负数视为未知转 null。 */
        fun nonNegativeOrNull(value: Int?): Int? = value?.takeIf { it >= 0 }
    }
}

/** 白名单配置脱敏结果：仅保留白名单键，并记录被过滤的键数量（不泄露被过滤的键名或值）。 */
@Serializable
data class RedactedConfigSummary(
    val schemaVersion: Int = OBSERVABILITY_SCHEMA_VERSION,
    val configHash: String? = null,
    val fields: Map<String, String> = emptyMap(),
    val omittedKeyCount: Int = 0,
)

/**
 * 统一隐私白名单与脱敏策略（纯逻辑，供 SQLite、时间线与 ZIP 导出共用）。
 *
 * 严格阻断：锁屏凭据/PIN/手势、Shizuku token、API 密钥、原始 OCR 文本、原始 UID、设备连接地址（IP:port/adb://）。
 */
object ObservabilityRedactor {
    const val REDACTED_UID = "[REDACTED_UID]"
    const val REDACTED_SECRET = "[REDACTED_SECRET]"
    const val REDACTED_PIN = "[REDACTED_PIN]"
    const val REDACTED_ADDRESS = "[REDACTED_ADDRESS]"
    const val REDACTED_OCR = "[REDACTED_OCR]"
    const val REDACTED_CRED = "[REDACTED_CRED]"

    private const val MAX_EVIDENCE_VALUE_LEN = 256
    private const val MIN_DYNAMIC_SECRET_LEN = 4

    /** `config.redacted.json` 严格白名单键集合；未列入的键一律不导出。 */
    val ALLOWED_CONFIG_KEYS: Set<String> = setOf(
        "schemaVersion",
        "appVersion",
        "buildType",
        "backend",
        "runMode",
        "resolutionPreset",
        "displayPolicySource",
        "requestedWidth",
        "requestedHeight",
        "requestedDpi",
        "manualResolutionPinned",
        "patrolOnly",
        "debugMode",
        "saveOnError",
        "configHash",
        "resourceLabel",
        "taskCount",
        "taskInstances",
        "entryNode",
        "appliedSummary",
        "ortAllowSpinningDisabled",
        "inferenceEp",
    )

    /** 严禁进入导出/证据包的敏感键名（命中任意词根即整项剔除，防止明文或无前缀值漏出）。 */
    private val FORBIDDEN_KEY_RE = Regex(
        """(?i)(?:^|[._\-\s])(?:""" +
            """uid|player_?uid|user_?id|account_?id|""" +
            """shizuku_?token|binder_?token|auth_?token|access_?token|refresh_?token|session_?token|token|""" +
            """api_?key|secret_?key|private_?key|client_?secret|secret|password|passwd|pwd|authorization|cookie|cdk|""" +
            """visit_?star_?code|star_?code|""" +
            """lock_?pin|unlock_?pin|pin_?code|pin|lockscreen|unlock_?gesture|gesture_?points|lock_?pattern|""" +
            """raw_?ocr|ocr_?text|full_?ocr|screen_?text|full_?text|recognized_?text|ocr_?lines|""" +
            """device_?address|adb_?address|connect_?address|endpoint|serial|device_?serial|ip_?address|ipv4|ipv6|mac_?address|bssid|ssid""" +
            """)(?:$|[._\-\s])""",
    )

    private val SAFE_KEY_EXCEPTIONS = setOf(
        "execution_id",
        "executionid",
        "task_id",
        "taskid",
        "task_instance_id",
        "taskinstanceid",
        "event_id",
        "eventid",
        "cause_event_id",
        "causeeventid",
        "app_session_id",
        "appsessionid",
        "attempt_id",
        "attemptid",
        "display_id",
        "displayid",
        "frame_id",
        "frameid",
        "step_id",
        "stepid",
        "node_id",
        "nodeid",
        "run_id",
        "runid",
        "manualresolutionpinned",
        "manual_resolution_pinned",
    )

    // #823：覆盖 UID：123、"uid": "123"、UID 123、UID123、用户ID、账号ID 等变体，同时保留 task_id / error_code
    private val UID_TEXT_RE = Regex(
        """(?i)((?:(?<![A-Za-z0-9_])(?:"?(?:player_?uid|uid)"?)|"?(?:用户ID|账号ID)"?)(?:\s*[:=：]\s*|\s+|(?=\d))["']?)(\d{3,14})(["']?)(?![A-Za-z0-9_])""",
    )
    private val BEARER_OR_KEY_RE = Regex(
        """(?i)\b(?:sk-[a-z0-9_-]{12,}|ghp_[a-z0-9]{16,}|akia[0-9a-z]{16}|bearer\s+[a-z0-9._~+/=-]{10,})\b""",
    )
    private val SECRET_KV_RE = Regex(
        """(?i)("?(?:\b(?:shizuku_?token|binder_?token|api_?key|access_?token|auth_?token|secret_?key|visit_?star_?code|star_?code|password|passwd|pwd|token|secret|authorization|cookie)\b)"?\s*[:=]\s*)(?!["']?\[REDACTED_|["']?\*{3}["']?(?:[\s,;&)\]}>]|$))(?:"[^"\r\n]*"|'[^'\r\n]*'|[^\s,;&)\]}>"']+)""",
    )
    private val PIN_KV_RE = Regex(
        """(?i)("?(?:\b(?:unlock_?pin|lock_?pin|lockscreen_?(?:pin|password|code)|pin_?code|pin|unlock_?gesture)\b)"?\s*[:=]\s*)(?!["']?\[REDACTED_|["']?\*{3}["']?(?:[\s,;&)\]}>]|$))(?:"[^"\r\n]*"|'[^'\r\n]*'|[^\s,;&)\]}>"']+)""",
    )
    private val URL_CRED_RE = Regex("""(?i)\b([a-z][a-z0-9+.-]*://)(?!\[REDACTED_CRED]@)([^/\s:@]+(?::[^/\s@]+)?@)""")
    private val IPV4_PORT_RE = Regex(
        """(?<![\d.])(?:(?:25[0-5]|2[0-4]\d|1?\d?\d)\.){3}(?:25[0-5]|2[0-4]\d|1?\d?\d)(?::\d{1,5})?(?![\d.])""",
    )
    private val IPV6_PORT_RE = Regex("""\[[0-9a-fA-F:]{2,}]:\d{1,5}""")
    private val ADB_OR_TCP_ADDR_RE = Regex("""(?i)\b(?:adb://[^\s,;'"`]+|tcp:\d{2,5}\b)""")
    private val ADDR_KV_RE = Regex(
        """(?i)("?(?:\b(?:device_?address|adb_?address|connect_?address|device_?serial)\b)"?\s*[:=]\s*)(?!"?\[REDACTED_)(?:"[^"\r\n]*"|'[^'\r\n]*'|[^\s,;&)\]}>"']+)""",
    )
    private val OCR_KV_RE = Regex(
        """(?i)("?(?:\b(?:raw_?ocr|ocr_?text|full_?ocr|screen_?text|recognized_?text)\b)"?\s*[:=]\s*)(?!"?\[REDACTED_)(?:"[^"\r\n]*"|'[^'\r\n]*'|[^\s,;&)\]}>"']+)""",
    )

    fun isForbiddenKey(key: String): Boolean {
        val normalized = key.trim().lowercase()
        if (normalized.isEmpty()) return true
        if (normalized in SAFE_KEY_EXCEPTIONS) return false
        return FORBIDDEN_KEY_RE.containsMatchIn(normalized)
    }

    fun redactText(input: String, dynamicSecrets: Collection<String> = emptyList()): String {
        if (input.isEmpty()) return input
        var text = input
        val orderedSecrets = dynamicSecrets
            .asSequence()
            .filter { it.length >= MIN_DYNAMIC_SECRET_LEN }
            .distinct()
            .sortedByDescending { it.length }
            .toList()
        for (secret in orderedSecrets) {
            text = text.replace(secret, REDACTED_SECRET)
        }
        text = URL_CRED_RE.replace(text) { m -> "${m.groupValues[1]}$REDACTED_CRED@" }
        text = BEARER_OR_KEY_RE.replace(text, REDACTED_SECRET)
        text = SECRET_KV_RE.replace(text) { m -> "${m.groupValues[1]}$REDACTED_SECRET" }
        text = PIN_KV_RE.replace(text) { m -> "${m.groupValues[1]}$REDACTED_PIN" }
        text = OCR_KV_RE.replace(text) { m -> "${m.groupValues[1]}$REDACTED_OCR" }
        text = ADDR_KV_RE.replace(text) { m -> "${m.groupValues[1]}$REDACTED_ADDRESS" }
        text = ADB_OR_TCP_ADDR_RE.replace(text, REDACTED_ADDRESS)
        text = IPV6_PORT_RE.replace(text, REDACTED_ADDRESS)
        text = IPV4_PORT_RE.replace(text, REDACTED_ADDRESS)
        text = UID_TEXT_RE.replace(text) { m -> "${m.groupValues[1]}$REDACTED_UID${m.groupValues[3]}" }
        return text
    }

    /** 过滤证据表：禁止键直接剔除，其余键的值执行文本脱敏并限长，防止整段 OCR/堆栈/原始 JSON 混入。 */
    fun sanitizeEvidence(
        raw: Map<String, String>,
        dynamicSecrets: Collection<String> = emptyList(),
    ): Map<String, String> {
        if (raw.isEmpty()) return emptyMap()
        val out = linkedMapOf<String, String>()
        for ((k, v) in raw) {
            if (isForbiddenKey(k)) continue
            val clean = redactText(v, dynamicSecrets)
            out[k] = if (clean.length > MAX_EVIDENCE_VALUE_LEN) {
                clean.take(MAX_EVIDENCE_VALUE_LEN) + "..."
            } else {
                clean
            }
        }
        return out
    }

    /** 严格按白名单导出配置摘要，绝不转储整份原始覆盖值或凭据。 */
    fun filterConfigWhitelist(
        rawConfig: Map<String, String>,
        configHash: String? = null,
        dynamicSecrets: Collection<String> = emptyList(),
    ): RedactedConfigSummary {
        val allowed = linkedMapOf<String, String>()
        var omitted = 0
        for ((k, v) in rawConfig) {
            if (k in ALLOWED_CONFIG_KEYS && !isForbiddenKey(k)) {
                allowed[k] = redactText(v, dynamicSecrets)
            } else {
                omitted++
            }
        }
        return RedactedConfigSummary(
            schemaVersion = OBSERVABILITY_SCHEMA_VERSION,
            configHash = configHash ?: allowed["configHash"],
            fields = allowed,
            omittedKeyCount = omitted,
        )
    }

    fun redactStructuredEvent(
        event: StructuredLogEvent,
        dynamicSecrets: Collection<String> = emptyList(),
    ): StructuredLogEvent = event.copy(
        evidence = sanitizeEvidence(event.evidence, dynamicSecrets),
    )
}
