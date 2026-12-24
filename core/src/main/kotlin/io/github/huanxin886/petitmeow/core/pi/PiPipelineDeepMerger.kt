package io.github.huanxin886.petitmeow.core.pi

import io.github.huanxin886.petitmeow.core.logging.ErrorCodeMeta
import io.github.huanxin886.petitmeow.core.logging.ErrorRetryPolicy
import io.github.huanxin886.petitmeow.core.logging.UnifiedRedactor
import java.io.File
import java.nio.charset.StandardCharsets
import java.security.MessageDigest
import java.util.Locale
import kotlin.math.abs
import kotlin.math.floor
import kotlin.math.round
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.doubleOrNull
import kotlinx.serialization.json.longOrNull

/** S1 配置预检与回执稳定错误码（与 C++ Agent 首次触控前本地校验逐字对齐）。 */
object PiConfigErrorCode {
    const val CONFIG_INVALID_JSON = "CONFIG_INVALID_JSON"
    const val CONFIG_TYPE_MISMATCH = "CONFIG_TYPE_MISMATCH"
    const val CONFIG_OUT_OF_RANGE = "CONFIG_OUT_OF_RANGE"
    const val CONFIG_INVALID_ENUM = "CONFIG_INVALID_ENUM"
    const val CONFIG_PATROL_ONLY_VIOLATION = "CONFIG_PATROL_ONLY_VIOLATION"
    const val CONFIG_SEMANTIC_HASH_MISMATCH = "CONFIG_SEMANTIC_HASH_MISMATCH"
    const val CONFIG_ACK_HASH_MISMATCH = "CONFIG_ACK_HASH_MISMATCH"
    const val CONFIG_ACK_WRONG_INSTANCE = "CONFIG_ACK_WRONG_INSTANCE"
    const val CONFIG_ACK_OUT_OF_ORDER = "CONFIG_ACK_OUT_OF_ORDER"
    const val CONFIG_ACK_DUPLICATE = "CONFIG_ACK_DUPLICATE"
    const val CONFIG_ACK_TIMEOUT = "CONFIG_ACK_TIMEOUT"
    const val CONFIG_ACK_REJECTED = "CONFIG_ACK_REJECTED"
    const val CONFIG_ACK_MALFORMED = "CONFIG_ACK_MALFORMED"
    const val CONFIG_ORT_SPINNING_VIOLATION = "CONFIG_ORT_SPINNING_VIOLATION"
    const val CONFIG_FALLBACK_REJECTED = "CONFIG_FALLBACK_REJECTED"

    /** 返回全部配置预检与运行期 ACK 校验错误码元数据，供 `ObservabilityErrorCode.catalog` 合并注册。 */
    fun observabilityCatalogEntries(): List<ErrorCodeMeta> = listOf(
        ErrorCodeMeta(
            code = CONFIG_ORT_SPINNING_VIOLATION,
            stage = "config",
            module = "config",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_config_ort_spinning_violation",
            nextActionKey = "obs_action_restart_run",
        ),
        ErrorCodeMeta(
            code = CONFIG_ACK_TIMEOUT,
            stage = "config",
            module = "config",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.LIMITED_RETRY,
            userHintKey = "obs_err_config_ack_timeout",
            nextActionKey = "obs_action_restart_run",
        ),
        ErrorCodeMeta(
            code = CONFIG_SEMANTIC_HASH_MISMATCH,
            stage = "config",
            module = "config",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_config_hash_mismatch",
            nextActionKey = "obs_action_check_task_config",
        ),
        ErrorCodeMeta(
            code = CONFIG_ACK_HASH_MISMATCH,
            stage = "config",
            module = "config",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_config_hash_mismatch",
            nextActionKey = "obs_action_check_task_config",
        ),
        ErrorCodeMeta(
            code = CONFIG_ACK_REJECTED,
            stage = "config",
            module = "config",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_config_ack_rejected",
            nextActionKey = "obs_action_check_task_config",
        ),
        ErrorCodeMeta(
            code = CONFIG_ACK_WRONG_INSTANCE,
            stage = "config",
            module = "config",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_config_ack_rejected",
            nextActionKey = "obs_action_export_diagnostics",
        ),
        ErrorCodeMeta(
            code = CONFIG_ACK_OUT_OF_ORDER,
            stage = "config",
            module = "config",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_config_ack_rejected",
            nextActionKey = "obs_action_export_diagnostics",
        ),
        ErrorCodeMeta(
            code = CONFIG_ACK_DUPLICATE,
            stage = "config",
            module = "config",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_config_ack_rejected",
            nextActionKey = "obs_action_export_diagnostics",
        ),
        ErrorCodeMeta(
            code = CONFIG_ACK_MALFORMED,
            stage = "config",
            module = "config",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.NO_RETRY,
            userHintKey = "obs_err_config_ack_rejected",
            nextActionKey = "obs_action_export_diagnostics",
        ),
        ErrorCodeMeta(
            code = CONFIG_INVALID_JSON,
            stage = "config",
            module = "config",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_config_validation_failed",
            nextActionKey = "obs_action_check_task_config",
        ),
        ErrorCodeMeta(
            code = CONFIG_TYPE_MISMATCH,
            stage = "config",
            module = "config",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_config_validation_failed",
            nextActionKey = "obs_action_check_task_config",
        ),
        ErrorCodeMeta(
            code = CONFIG_OUT_OF_RANGE,
            stage = "config",
            module = "config",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_config_validation_failed",
            nextActionKey = "obs_action_check_task_config",
        ),
        ErrorCodeMeta(
            code = CONFIG_INVALID_ENUM,
            stage = "config",
            module = "config",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_config_validation_failed",
            nextActionKey = "obs_action_check_task_config",
        ),
        ErrorCodeMeta(
            code = CONFIG_PATROL_ONLY_VIOLATION,
            stage = "config",
            module = "config",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_config_validation_failed",
            nextActionKey = "obs_action_check_task_config",
        ),
        ErrorCodeMeta(
            code = CONFIG_FALLBACK_REJECTED,
            stage = "config",
            module = "config",
            requiredEvidenceKeys = emptySet(),
            retryPolicy = ErrorRetryPolicy.USER_ACTION_REQUIRED,
            userHintKey = "obs_err_config_validation_failed",
            nextActionKey = "obs_action_check_task_config",
        ),
    )
}

class PiConfigAckMismatchException(
    message: String,
    val errorCode: String = PiConfigErrorCode.CONFIG_SEMANTIC_HASH_MISMATCH,
) : IllegalStateException(message)

/** 配置语义子集预检与归一化结果：严格区分原始请求值与归一化期望值，非法输入先硬拒绝而不静默钳位放行。 */
sealed interface PiNormalizedConfigResult {
    val action: String
    val requestedValues: JsonObject

    data class Valid(
        override val action: String,
        override val requestedValues: JsonObject,
        val normalizedExpected: JsonObject,
        val canonicalSemanticJson: String,
        val semanticHash: String,
        val requirePatrolOnly: Boolean? = null,
    ) : PiNormalizedConfigResult

    data class Rejected(
        override val action: String,
        val errorCode: String,
        val detail: String,
        override val requestedValues: JsonObject,
    ) : PiNormalizedConfigResult
}

@Serializable
data class PiRunConfigStamp(
    val sessionId: String,
    val taskName: String,
    val entryNode: String,
    val configHash: String,
    val canonicalOverrideJson: String,
    val schemaVersion: Int = PiPipelineDeepMerger.CONFIG_ACK_SCHEMA_VERSION,
    val taskInstanceId: String = "",
    val action: String = entryNode,
    val sequence: Int = 1,
    val semanticHash: String = "",
    val requestedJson: String = "",
    val expectedSemanticJson: String = "",
    val requirePatrolOnly: Boolean? = null,
    /** 与 [PiPipelineDeepMerger.willInjectStamp] 同源：仅真正注戳的自定义动作才期待 C++ 回执。 */
    val expectsAck: Boolean = true,
)

@Serializable
data class PiConfigAck(
    val sessionId: String,
    val taskName: String,
    val appliedConfigHash: String,
    val ortAllowSpinningDisabled: Boolean = true,
    val appliedSummary: String = "",
    val schemaVersion: Int = 1,
    val taskInstanceId: String = "",
    val action: String = "",
    val sequence: Int = 0,
    val semanticHash: String = "",
    val accepted: Boolean = true,
    val rejectCode: String = "",
    val rejectReason: String = "",
    val actualValues: JsonObject? = null,
    val runtimeMeta: JsonObject? = null,
)

/**
 * 防止 MaaFramework 对 `custom_action_param` 的整对象替换覆盖基础 pipeline 字段，
 * 同时提供 S1 语义子集版本化归一化、SHA-256 戳记注入与 `@@PETIT:CONFIG_ACK@@` 核验。
 */
object PiPipelineDeepMerger {

    const val PETIT_CONFIG_ACK_PREFIX = "@@PETIT:CONFIG_ACK@@"
    const val PETIT_STAMP_PARAM_KEY = "_petit_stamp"
    const val CONFIG_ACK_SCHEMA_VERSION = 2
    const val ACTION_COASTAL_FISHING = "PetitCoastalFishing"

    private const val MAX_CATCHES_MIN = 0
    private const val MAX_CATCHES_MAX = 200
    private const val CUSTOM_CATCHES_MIN = 0
    private const val CUSTOM_CATCHES_MAX = 999
    private const val NO_CATCH_STOP_MIN = 0
    private const val NO_CATCH_STOP_MAX = 999
    private const val PATROL_MINUTES_MIN = 0.0
    private const val PATROL_MINUTES_MAX = 180.0
    private const val CUSTOM_DURATION_MINUTES_MIN = 0.0
    private const val CUSTOM_DURATION_MINUTES_MAX = 1440.0
    private const val UNBOUNDED_PATROL_SECONDS = 86_400
    private const val MIN_PATROL_SECONDS = 6
    private const val CONTOUR_OFFSET_MIN = 45.0
    private const val CONTOUR_OFFSET_MAX = 220.0
    /** 对齐 C++ `JsonValue::dump()` 的 IEEE-754 double 精确整数上限（2^53）。 */
    private const val MAX_EXACT_DOUBLE_INT = 9_007_199_254_740_992.0

    private val canonicalJson = Json {
        encodeDefaults = true
        explicitNulls = false
        ignoreUnknownKeys = true
        prettyPrint = false
    }

    /** 排除时间戳、戳记与哈希字段本身，避免易变元信息破坏跨端语义哈希一致性。 */
    private val EXCLUDED_SEMANTIC_KEYS = setOf(
        PETIT_STAMP_PARAM_KEY,
        "timestamp",
        "timestampMs",
        "timestampEpochMs",
        "timestamp_ms",
        "wallTime",
        "wallTimeEpochMs",
        "wall_time",
        "exportedAt",
        "createdAt",
        "updatedAt",
        "configHash",
        "appliedConfigHash",
        "semanticHash",
        "semantic_hash",
        "config_hash",
        "hash",
        "sha256",
    )

    private val COASTAL_BOOL_FIELDS = setOf(
        "patrol_only",
        "map_nav_to_start",
        "init_start_point",
        "use_map",
        "continuous_sprint",
        "auto_nav_to_coast",
        "use_cached_map",
        "auto_claim_footprints",
        "custom_stop",
        "use_onnx",
        "auto_eat",
        "ocr_catch_name",
        "auto_radiant_screenshot",
        "radiant_screenshot_mask_uid",
        "gentle_redline",
        "use_knock_audio",
        "avoid_competition",
        "enable_visit_unstuck",
        "auto_jump",
        "motion_lead",
        "auto_calibrate_reticle",
        "reticle_motion_lead",
    )

    private val VALID_PATROL_MODES = setOf("loop", "one_way")
    private val VALID_NAV_MODES = setOf("coastal_visual", "river_visual", "map_patrol", "white_line")
    private val VALID_CHECKPOINT_DENSITIES = setOf("low", "medium", "high")
    private val VALID_SHORE_MODES = setOf("legacy_1d", "contour_2d")
    private val VALID_TARGET_QUALITIES = setOf("all", "gold_priority", "small", "medium", "large", "golden")
    private val VALID_CAST_STRATEGIES = setOf(
        "v034_classic",
        "mobile_refined",
        "center_recheck",
        "flick_cast",
        "adaptive_flick",
        "independent_reticle",
        "v037_fast_precise",
        "v040_adaptive",
    )
    private val VALID_SPRINT_MODES = setOf("smart", "always", "off")

    /** 加载所有 `<resourceDir>/pipeline/` JSON 节点，支持 PI V2 多路径合并。 */
    fun loadBasePipelineNodes(resourceDirs: List<File>): Map<String, JsonObject> {
        val mergedNodes = linkedMapOf<String, JsonObject>()
        for (resDir in resourceDirs) {
            val pipelineDir = File(resDir, "pipeline")
            if (!pipelineDir.isDirectory) continue
            val files = pipelineDir.walkTopDown()
                .filter { it.isFile && it.extension.equals("json", ignoreCase = true) }
                .sortedBy { it.relativeTo(pipelineDir).invariantSeparatorsPath }
            for (file in files) {
                val parsed = runCatching { canonicalJson.parseToJsonElement(file.readText(StandardCharsets.UTF_8)) }
                    .getOrNull() as? JsonObject ?: continue
                for ((nodeName, nodeVal) in parsed) {
                    if (nodeName.startsWith("$")) continue
                    val nodeObj = nodeVal as? JsonObject ?: continue
                    val existing = mergedNodes[nodeName]
                    mergedNodes[nodeName] = if (existing != null) deepMergeObjects(existing, nodeObj) else nodeObj
                }
            }
        }
        return mergedNodes
    }

    /** 先用基础 pipeline 的 `custom_action_param` 垫底，再递归合并全部 PI V2 option patch。 */
    fun mergeWithBaseParams(
        baseNodes: Map<String, JsonObject>,
        optionPatches: List<JsonObject>,
    ): List<JsonObject> {
        if (optionPatches.isEmpty()) return emptyList()
        var combinedOverlay = JsonObject(emptyMap())
        for (patch in optionPatches) {
            combinedOverlay = deepMergeObjects(combinedOverlay, patch)
        }
        if (combinedOverlay.isEmpty()) return emptyList()

        val enriched = linkedMapOf<String, JsonElement>()
        for ((nodeName, patchVal) in combinedOverlay) {
            val patchNode = patchVal as? JsonObject
            val baseNode = baseNodes[nodeName]
            if (patchNode == null || baseNode == null) {
                enriched[nodeName] = patchVal
                continue
            }
            val seededFields = linkedMapOf<String, JsonElement>()
            for (wholeReplaceKey in WHOLE_OBJECT_PARAM_KEYS) {
                if (wholeReplaceKey in patchNode && wholeReplaceKey in baseNode) {
                    val baseParam = baseNode[wholeReplaceKey]
                    if (baseParam is JsonObject) {
                        seededFields[wholeReplaceKey] = baseParam
                    }
                }
            }
            val baseSeedObj = JsonObject(seededFields)
            enriched[nodeName] = deepMergeObjects(baseSeedObj, patchNode)
        }
        return listOf(canonicalizeObject(JsonObject(enriched)))
    }

    /**
     * 提取目标入口节点最终生效的 `custom_action_param`。
     * 若节点声明的 `custom_action_param` 非合法 JSON 对象则返回 null，交由上层硬拒绝。
     */
    fun extractEffectiveCustomActionParam(
        baseNodes: Map<String, JsonObject>,
        entryNode: String,
        mergedOverrides: List<JsonObject>,
    ): JsonObject? {
        val baseNode = baseNodes[entryNode]
        var result: JsonObject = when (val baseParam = baseNode?.get("custom_action_param")) {
            null -> JsonObject(emptyMap())
            is JsonObject -> baseParam
            else -> return null
        }
        for (patch in mergedOverrides) {
            val nodeEl = patch[entryNode] ?: continue
            val nodeObj = nodeEl as? JsonObject ?: return null
            if ("custom_action_param" !in nodeObj) continue
            val paramEl = nodeObj["custom_action_param"]
            if (paramEl !is JsonObject) return null
            result = deepMergeObjects(result, paramEl)
        }
        return result
    }

    /**
     * 对 `custom_action_param` 执行 S1 严格类型/范围/枚举校验并归一化到跨端统一语义子集。
     * 任何非法类型、越界值、未知枚举或纯巡逻违约都在此硬拒绝，严禁静默钳位或回落后继续算哈希放行。
     */
    fun normalizeAndValidateActionParam(
        action: String,
        customActionParam: JsonObject,
        requirePatrolOnly: Boolean? = null,
    ): PiNormalizedConfigResult {
        val requestedClean = sanitizeSensitiveSemanticFields(stripNonSemanticFields(customActionParam))
        if (action != ACTION_COASTAL_FISHING) {
            val semantic = buildGenericSemanticSubset(action, requestedClean)
            val canonical = encodeCanonicalObject(semantic)
            return PiNormalizedConfigResult.Valid(
                action = action,
                requestedValues = canonicalizeObject(requestedClean),
                normalizedExpected = semantic,
                canonicalSemanticJson = canonical,
                semanticHash = sha256Hex(canonical),
                requirePatrolOnly = requirePatrolOnly,
            )
        }

        // 1. 严格布尔类型校验（拒绝字符串 "true"/"false"、数字 0/1、null 或复合对象）
        for (field in COASTAL_BOOL_FIELDS) {
            if (field in requestedClean) {
                parseStrictBoolean(requestedClean[field])
                    ?: return rejected(
                        action,
                        PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
                        "field '$field' must be strict JSON boolean, got ${requestedClean[field]}",
                        requestedClean,
                    )
            }
        }

        // 2. 严格整型/数值范围校验（先拒后算，禁止静默 clamp 放行）
        val maxCatches = if ("max_catches" in requestedClean) {
            parseStrictIntInRange(
                element = requestedClean["max_catches"],
                field = "max_catches",
                min = MAX_CATCHES_MIN,
                max = MAX_CATCHES_MAX,
                action = action,
                requestedClean = requestedClean,
            ) ?: return rejectedIntResult(requestedClean["max_catches"], "max_catches", MAX_CATCHES_MIN, MAX_CATCHES_MAX, action, requestedClean)
        } else {
            0
        }

        val customTargetCatches = if ("custom_target_catches" in requestedClean) {
            parseStrictIntInRange(
                element = requestedClean["custom_target_catches"],
                field = "custom_target_catches",
                min = CUSTOM_CATCHES_MIN,
                max = CUSTOM_CATCHES_MAX,
                action = action,
                requestedClean = requestedClean,
            ) ?: return rejectedIntResult(requestedClean["custom_target_catches"], "custom_target_catches", CUSTOM_CATCHES_MIN, CUSTOM_CATCHES_MAX, action, requestedClean)
        } else {
            0
        }

        if ("no_catch_stop_minutes" in requestedClean) {
            parseStrictIntInRange(
                element = requestedClean["no_catch_stop_minutes"],
                field = "no_catch_stop_minutes",
                min = NO_CATCH_STOP_MIN,
                max = NO_CATCH_STOP_MAX,
                action = action,
                requestedClean = requestedClean,
            ) ?: return rejectedIntResult(
                requestedClean["no_catch_stop_minutes"],
                "no_catch_stop_minutes",
                NO_CATCH_STOP_MIN,
                NO_CATCH_STOP_MAX,
                action,
                requestedClean,
            )
        }

        val patrolMinutes = if ("patrol_minutes" in requestedClean) {
            val parsed = parseStrictDoubleInRange(
                element = requestedClean["patrol_minutes"],
                min = 0.0,
                max = PATROL_MINUTES_MAX,
            ) ?: return rejectedDoubleResult(requestedClean["patrol_minutes"], "patrol_minutes", PATROL_MINUTES_MIN, PATROL_MINUTES_MAX, action, requestedClean)
            if (parsed != 0.0 && parsed < 0.05) {
                return rejected(
                    action,
                    PiConfigErrorCode.CONFIG_OUT_OF_RANGE,
                    "field 'patrol_minutes'=$parsed out of allowed range (0 or [0.05, $PATROL_MINUTES_MAX])",
                    requestedClean,
                )
            }
            parsed
        } else {
            0.0
        }

        val customMaxDurationMinutes = if ("custom_max_duration_minutes" in requestedClean) {
            parseStrictDoubleInRange(
                element = requestedClean["custom_max_duration_minutes"],
                min = CUSTOM_DURATION_MINUTES_MIN,
                max = CUSTOM_DURATION_MINUTES_MAX,
            ) ?: return rejectedDoubleResult(
                requestedClean["custom_max_duration_minutes"],
                "custom_max_duration_minutes",
                CUSTOM_DURATION_MINUTES_MIN,
                CUSTOM_DURATION_MINUTES_MAX,
                action,
                requestedClean,
            )
        } else {
            0.0
        }

        if ("contour_offset_px" in requestedClean) {
            parseStrictDoubleInRange(
                element = requestedClean["contour_offset_px"],
                min = CONTOUR_OFFSET_MIN,
                max = CONTOUR_OFFSET_MAX,
            ) ?: return rejectedDoubleResult(
                requestedClean["contour_offset_px"],
                "contour_offset_px",
                CONTOUR_OFFSET_MIN,
                CONTOUR_OFFSET_MAX,
                action,
                requestedClean,
            )
        }

        // 地图寻路超时为增量可选键：存在时严格校验数值与范围 [15, 600] 秒，不改动 16 键黄金语义子集
        if ("map_nav_timeout_s" in requestedClean) {
            parseStrictDoubleInRange(
                element = requestedClean["map_nav_timeout_s"],
                min = 15.0,
                max = 600.0,
            ) ?: return rejectedDoubleResult(
                requestedClean["map_nav_timeout_s"],
                "map_nav_timeout_s",
                15.0,
                600.0,
                action,
                requestedClean,
            )
        }

        // 3. 严格枚举与字符串校验
        val patrolMode = if ("patrol_mode" in requestedClean) {
            val raw = parseStrictString(requestedClean["patrol_mode"])
                ?: return rejected(
                    action,
                    PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
                    "field 'patrol_mode' must be string, got ${requestedClean["patrol_mode"]}",
                    requestedClean,
                )
            if (raw !in VALID_PATROL_MODES) {
                return rejected(
                    action,
                    PiConfigErrorCode.CONFIG_INVALID_ENUM,
                    "unsupported patrol_mode '$raw'",
                    requestedClean,
                )
            }
            raw
        } else {
            "loop"
        }

        val navMode = if ("nav_mode" in requestedClean) {
            val raw = parseStrictString(requestedClean["nav_mode"])
                ?: return rejected(
                    action,
                    PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
                    "field 'nav_mode' must be string, got ${requestedClean["nav_mode"]}",
                    requestedClean,
                )
            if (raw !in VALID_NAV_MODES) {
                return rejected(
                    action,
                    PiConfigErrorCode.CONFIG_INVALID_ENUM,
                    "unsupported nav_mode '$raw'",
                    requestedClean,
                )
            }
            raw
        } else {
            "coastal_visual"
        }

        val shoreMode = if ("shore_mode" in requestedClean) {
            val raw = parseStrictString(requestedClean["shore_mode"])
                ?: return rejected(
                    action,
                    PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
                    "field 'shore_mode' must be string, got ${requestedClean["shore_mode"]}",
                    requestedClean,
                )
            if (raw !in VALID_SHORE_MODES) {
                return rejected(
                    action,
                    PiConfigErrorCode.CONFIG_INVALID_ENUM,
                    "unsupported shore_mode '$raw'",
                    requestedClean,
                )
            }
            raw
        } else {
            "contour_2d"
        }

        if ("target_quality" in requestedClean) {
            val rawQuality = parseStrictString(requestedClean["target_quality"])
                ?: return rejected(
                    action,
                    PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
                    "field 'target_quality' must be string, got ${requestedClean["target_quality"]}",
                    requestedClean,
                )
            if (rawQuality !in VALID_TARGET_QUALITIES) {
                return rejected(
                    action,
                    PiConfigErrorCode.CONFIG_INVALID_ENUM,
                    "unsupported target_quality '$rawQuality'",
                    requestedClean,
                )
            }
        }

        // 寻路检查点密度为增量可选键：存在时严格校验类型与白名单（low/medium/high），不改动 16 键黄金语义子集
        if ("map_checkpoint_density" in requestedClean) {
            val rawDensity = parseStrictString(requestedClean["map_checkpoint_density"])
                ?: return rejected(
                    action,
                    PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
                    "field 'map_checkpoint_density' must be string, got ${requestedClean["map_checkpoint_density"]}",
                    requestedClean,
                )
            if (rawDensity !in VALID_CHECKPOINT_DENSITIES) {
                return rejected(
                    action,
                    PiConfigErrorCode.CONFIG_INVALID_ENUM,
                    "unsupported map_checkpoint_density '$rawDensity'",
                    requestedClean,
                )
            }
        }

        // 抛竿策略为增量可选键：缺省按 C++ 默认 v040_adaptive 放行；存在时严格校验类型与枚举，不改动 16 键黄金语义子集
        if ("cast_strategy" in requestedClean) {
            val rawCastStrategy = parseStrictString(requestedClean["cast_strategy"])
                ?: return rejected(
                    action,
                    PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
                    "field 'cast_strategy' must be string, got ${requestedClean["cast_strategy"]}",
                    requestedClean,
                )
            if (rawCastStrategy !in VALID_CAST_STRATEGIES) {
                return rejected(
                    action,
                    PiConfigErrorCode.CONFIG_INVALID_ENUM,
                    "unsupported cast_strategy '$rawCastStrategy'",
                    requestedClean,
                )
            }
        }

        // 焕彩截图目录为增量可选键：存在时严格校验为字符串且不含路径遍历/非法字符，不改动 16 键黄金语义子集
        if ("radiant_screenshot_dir" in requestedClean) {
            parseStrictString(requestedClean["radiant_screenshot_dir"])
                ?: return rejected(
                    action,
                    PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
                    "field 'radiant_screenshot_dir' must be string, got ${requestedClean["radiant_screenshot_dir"]}",
                    requestedClean,
                )
        }

        // 跑步模式为增量可选键：存在时严格校验类型与白名单（大小写不敏感归一小写），
        // 按 C++ PatrolSprintMode 规则投影到 16 键 semanticSubset.continuous_sprint，保证黄金哈希零漂移
        val normalizedSprintMode = if ("sprint_mode" in requestedClean) {
            val rawSprintMode = parseStrictString(requestedClean["sprint_mode"])
                ?: return rejected(
                    action,
                    PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
                    "field 'sprint_mode' must be string, got ${requestedClean["sprint_mode"]}",
                    requestedClean,
                )
            val lowered = rawSprintMode.lowercase(Locale.ROOT)
            if (lowered !in VALID_SPRINT_MODES) {
                return rejected(
                    action,
                    PiConfigErrorCode.CONFIG_INVALID_ENUM,
                    "unsupported sprint_mode '$rawSprintMode'",
                    requestedClean,
                )
            }
            lowered
        } else {
            null
        }

        // 4. 按 C++ PatrolFishingConfig 缺省与 S1 语义归一（与 #91/#93 逐字节对齐）
        val patrolOnly = parseStrictBoolean(requestedClean["patrol_only"]) ?: false
        if (requirePatrolOnly == true && !patrolOnly) {
            return rejected(
                action,
                PiConfigErrorCode.CONFIG_PATROL_ONLY_VIOLATION,
                "pure patrol lock requires patrol_only=true, got false",
                requestedClean,
            )
        }

        val hasMapNavToStart = "map_nav_to_start" in requestedClean
        val hasLegacyUseMap = "use_map" in requestedClean
        var mapNavToStart = parseStrictBoolean(requestedClean["map_nav_to_start"]) ?: true
        var useMap = parseStrictBoolean(requestedClean["use_map"]) ?: true
        if (hasMapNavToStart && !hasLegacyUseMap) {
            useMap = mapNavToStart || (navMode == "map_patrol")
        } else if (hasLegacyUseMap && !hasMapNavToStart) {
            mapNavToStart = useMap
        }
        val initStartPoint = parseStrictBoolean(requestedClean["init_start_point"]) ?: false
        // 显式提供 sprint_mode 时以之投影 continuous_sprint（off -> false，smart/always -> true）；
        // 缺省 sprint_mode 时兼容旧配置按 continuous_sprint 布尔值（缺省 true），非布尔值已在步骤 1 硬拒绝
        val continuousSprint = if (normalizedSprintMode != null) {
            normalizedSprintMode != "off"
        } else {
            parseStrictBoolean(requestedClean["continuous_sprint"]) ?: true
        }
        val rawAutoNavToCoast = parseStrictBoolean(requestedClean["auto_nav_to_coast"]) ?: true
        val rawUseCachedMap = parseStrictBoolean(requestedClean["use_cached_map"]) ?: true
        // C++ PatrolFishingConfig 默认 auto_claim_footprints = true（fishing.json 显式写 false）；
        // 纯巡逻模式下强制归一为 false，禁止足迹领取干扰巡逻。
        val rawAutoClaimFootprints = parseStrictBoolean(requestedClean["auto_claim_footprints"]) ?: true
        val customStop = parseStrictBoolean(requestedClean["custom_stop"]) ?: false
        val useOnnx = parseStrictBoolean(requestedClean["use_onnx"]) ?: true

        val effectiveAutoClaimFootprints = if (patrolOnly) false else rawAutoClaimFootprints
        val effectiveMaxCatches = when {
            patrolOnly -> 0
            customStop -> customTargetCatches
            else -> maxCatches
        }
        val catchLimitActive = !patrolOnly && effectiveMaxCatches > 0
        val effectivePatrolMinutes = if (customStop) {
            if (customMaxDurationMinutes > 0.0) customMaxDurationMinutes else CUSTOM_DURATION_MINUTES_MAX
        } else {
            if (patrolMinutes > 0.0) patrolMinutes else CUSTOM_DURATION_MINUTES_MAX
        }
        val effectivePatrolSeconds = roundHalfAwayFromZero(effectivePatrolMinutes * 60.0)
            .coerceIn(MIN_PATROL_SECONDS, UNBOUNDED_PATROL_SECONDS)
        val effectiveMapNavToStart = useMap && mapNavToStart
        val effectiveUseMap = useMap && (mapNavToStart || navMode == "map_patrol")
        val effectiveAutoNavToCoast = effectiveMapNavToStart && rawAutoNavToCoast
        val effectiveUseCachedMap = effectiveUseMap && rawUseCachedMap

        // 16 键严格 ASCII 升序、零浮点，跨 Kotlin/C++（[影响 SP-01]）逐字节一致；
        // map_nav_to_start / init_start_point / nav_mode 已做强类型/枚举校验并投影至 use_map / effective_* 字段。
        val semanticSubset = JsonObject(
            linkedMapOf(
                "action" to JsonPrimitive(ACTION_COASTAL_FISHING),
                "auto_claim_footprints" to JsonPrimitive(effectiveAutoClaimFootprints),
                "catch_limit_active" to JsonPrimitive(catchLimitActive),
                "continuous_sprint" to JsonPrimitive(continuousSprint),
                "custom_stop" to JsonPrimitive(customStop),
                "effective_auto_nav_to_coast" to JsonPrimitive(effectiveAutoNavToCoast),
                "effective_max_catches" to JsonPrimitive(effectiveMaxCatches),
                "effective_patrol_seconds" to JsonPrimitive(effectivePatrolSeconds),
                "effective_use_cached_map" to JsonPrimitive(effectiveUseCachedMap),
                "effective_use_map" to JsonPrimitive(effectiveUseMap),
                "patrol_mode" to JsonPrimitive(patrolMode),
                "patrol_only" to JsonPrimitive(patrolOnly),
                "schema_version" to JsonPrimitive(CONFIG_ACK_SCHEMA_VERSION),
                "shore_mode" to JsonPrimitive(shoreMode),
                "use_map" to JsonPrimitive(effectiveUseMap),
                "use_onnx" to JsonPrimitive(useOnnx),
            ),
        )
        val canonicalSemanticJson = encodeCanonicalObject(semanticSubset)
        return PiNormalizedConfigResult.Valid(
            action = ACTION_COASTAL_FISHING,
            requestedValues = canonicalizeObject(requestedClean),
            normalizedExpected = semanticSubset,
            canonicalSemanticJson = canonicalSemanticJson,
            semanticHash = sha256Hex(canonicalSemanticJson),
            requirePatrolOnly = requirePatrolOnly,
        )
    }

    /** 仅对规范化后的同一语义子集计算 SHA-256（防御性排除时间戳与哈希字段自身）。 */
    fun computeSemanticHash(semanticSubset: JsonObject): String {
        val cleaned = stripNonSemanticFields(semanticSubset)
        return sha256Hex(encodeCanonicalObject(cleaned))
    }

    fun encodeCanonicalObject(obj: JsonObject): String =
        canonicalJson.encodeToString(JsonObject.serializer(), canonicalizeObject(obj))

    fun stampTaskOverride(
        sessionId: String,
        taskName: String,
        entryNode: String,
        mergedOverrides: List<JsonObject>,
        taskInstanceId: String = "",
        action: String = entryNode,
        sequence: Int = 1,
        semanticHash: String = "",
        requestedJson: String = "",
        expectedSemanticJson: String = "",
        requirePatrolOnly: Boolean? = null,
        expectsAck: Boolean = true,
    ): PiRunConfigStamp {
        val canonicalArray = JsonArray(mergedOverrides.map(::canonicalizeElement))
        val encoded = canonicalJson.encodeToString(JsonArray.serializer(), canonicalArray)
        return PiRunConfigStamp(
            sessionId = sessionId,
            taskName = taskName,
            entryNode = entryNode,
            configHash = sha256Hex("$taskName|$entryNode|$encoded"),
            canonicalOverrideJson = encoded,
            schemaVersion = CONFIG_ACK_SCHEMA_VERSION,
            taskInstanceId = taskInstanceId,
            action = action,
            sequence = sequence,
            semanticHash = semanticHash,
            requestedJson = requestedJson,
            expectedSemanticJson = expectedSemanticJson,
            requirePatrolOnly = requirePatrolOnly,
            expectsAck = expectsAck,
        )
    }

    /** 判断某入口节点在派发时是否真的会注入 `_petit_stamp`，供注戳与回执期待表单一事实源共用。 */
    fun willInjectStamp(
        baseNodes: Map<String, JsonObject>,
        entryNode: String,
        mergedOverrides: List<JsonObject>,
        semanticHash: String = "",
    ): Boolean {
        val baseEntry = baseNodes[entryNode]
        val baseIsCustom = (baseEntry?.get("action") as? JsonPrimitive)?.content == "Custom" ||
            baseEntry?.containsKey("custom_action_param") == true
        val overrideHasCustomParam = mergedOverrides.any { patch ->
            (patch[entryNode] as? JsonObject)?.containsKey("custom_action_param") == true
        }
        return baseIsCustom || overrideHasCustomParam || semanticHash.isNotBlank()
    }

    fun verifyAckOrThrow(stamp: PiRunConfigStamp, ack: PiConfigAck) {
        if (ack.sessionId != stamp.sessionId || ack.taskName != stamp.taskName) {
            throw PiConfigAckMismatchException(
                message = "Ack target mismatch: expected ${stamp.sessionId}/${stamp.taskName}, got ${ack.sessionId}/${ack.taskName}",
                errorCode = PiConfigErrorCode.CONFIG_ACK_WRONG_INSTANCE,
            )
        }
        if (stamp.taskInstanceId.isNotBlank() && (ack.schemaVersion >= 2 || ack.taskInstanceId.isNotBlank())) {
            if (ack.taskInstanceId != stamp.taskInstanceId) {
                throw PiConfigAckMismatchException(
                    message = "Ack taskInstanceId mismatch on ${stamp.taskName}: expected ${stamp.taskInstanceId}, got ${ack.taskInstanceId}",
                    errorCode = PiConfigErrorCode.CONFIG_ACK_WRONG_INSTANCE,
                )
            }
        }
        if (ack.schemaVersion >= 2) {
            if (ack.action.isNotBlank() && stamp.action.isNotBlank() && ack.action != stamp.action) {
                throw PiConfigAckMismatchException(
                    message = "Ack action mismatch: expected ${stamp.action}, got ${ack.action}",
                    errorCode = PiConfigErrorCode.CONFIG_ACK_WRONG_INSTANCE,
                )
            }
            if (stamp.sequence > 0 && ack.sequence != stamp.sequence) {
                throw PiConfigAckMismatchException(
                    message = "Ack sequence mismatch on ${stamp.taskInstanceId.ifBlank { stamp.taskName }}: expected ${stamp.sequence}, got ${ack.sequence}",
                    errorCode = PiConfigErrorCode.CONFIG_ACK_OUT_OF_ORDER,
                )
            }
            if (!ack.accepted) {
                val code = ack.rejectCode.ifBlank { PiConfigErrorCode.CONFIG_ACK_REJECTED }
                val reason = ack.rejectReason.ifBlank { "agent rejected config before first touch" }
                throw PiConfigAckMismatchException(
                    message = "[$code] Agent rejected ${stamp.taskName} (${stamp.taskInstanceId}): $reason",
                    errorCode = code,
                )
            }
        }
        if (ack.appliedConfigHash != stamp.configHash) {
            throw PiConfigAckMismatchException(
                message = "PI V2 override hash mismatch on ${stamp.taskName}: expected ${stamp.configHash}, agent applied ${ack.appliedConfigHash}",
                errorCode = PiConfigErrorCode.CONFIG_SEMANTIC_HASH_MISMATCH,
            )
        }
        if (ack.schemaVersion >= 2 && stamp.semanticHash.isNotBlank()) {
            if (ack.semanticHash != stamp.semanticHash) {
                throw PiConfigAckMismatchException(
                    message = "Semantic hash mismatch on ${stamp.taskName} (${stamp.taskInstanceId}): expected ${stamp.semanticHash}, agent computed ${ack.semanticHash}",
                    errorCode = PiConfigErrorCode.CONFIG_SEMANTIC_HASH_MISMATCH,
                )
            }
            val actual = ack.actualValues
            if (actual != null) {
                val recomputed = computeSemanticHash(actual)
                if (recomputed != ack.semanticHash || recomputed != stamp.semanticHash) {
                    throw PiConfigAckMismatchException(
                        message = "Agent actualValues semantic hash drift on ${stamp.taskName}: expected=${stamp.semanticHash}, ack=${ack.semanticHash}, recomputed=$recomputed, actual=${encodeCanonicalObject(actual)}",
                        errorCode = PiConfigErrorCode.CONFIG_SEMANTIC_HASH_MISMATCH,
                    )
                }
                if (stamp.requirePatrolOnly == true) {
                    val actualPatrolOnly = parseStrictBoolean(actual["patrol_only"])
                    if (actualPatrolOnly != true) {
                        throw PiConfigAckMismatchException(
                            message = "Pure patrol lock violated in agent actualValues on ${stamp.taskInstanceId}: patrol_only=${actual["patrol_only"]}",
                            errorCode = PiConfigErrorCode.CONFIG_PATROL_ONLY_VIOLATION,
                        )
                    }
                }
            }
        }
        if (!ack.ortAllowSpinningDisabled) {
            throw PiConfigAckMismatchException(
                message = "Agent violated ORT no-double-spin invariant (session.intra_op.allow_spinning must be 0)",
                errorCode = PiConfigErrorCode.CONFIG_ORT_SPINNING_VIOLATION,
            )
        }
    }

    /**
     * 在计算完 [stamp] 之后将 `_petit_stamp` 注入 [entryNode] 的 `custom_action_param`；
     * 即使 `baseNodes` 为空，只要覆写含 `custom_action_param` 或已携带 `semanticHash` 也会注入戳记。
     */
    fun injectStampIntoOverrides(
        baseNodes: Map<String, JsonObject>,
        entryNode: String,
        mergedOverrides: List<JsonObject>,
        stamp: PiRunConfigStamp,
    ): List<JsonObject> {
        if (!willInjectStamp(baseNodes, entryNode, mergedOverrides, stamp.semanticHash)) {
            return mergedOverrides
        }
        val baseEntry = baseNodes[entryNode]

        val stampFields = linkedMapOf<String, JsonElement>(
            "schemaVersion" to JsonPrimitive(stamp.schemaVersion),
            "sessionId" to JsonPrimitive(stamp.sessionId),
            "taskInstanceId" to JsonPrimitive(stamp.taskInstanceId),
            "taskName" to JsonPrimitive(stamp.taskName),
            "entryNode" to JsonPrimitive(stamp.entryNode),
            "action" to JsonPrimitive(stamp.action.ifBlank { stamp.entryNode }),
            "sequence" to JsonPrimitive(stamp.sequence),
            "configHash" to JsonPrimitive(stamp.configHash),
        )
        if (stamp.semanticHash.isNotBlank()) {
            stampFields["semanticHash"] = JsonPrimitive(stamp.semanticHash)
        }
        if (stamp.requirePatrolOnly != null) {
            stampFields["requirePatrolOnly"] = JsonPrimitive(stamp.requirePatrolOnly)
        }
        val stampObj = JsonObject(stampFields)
        val baseCustomParam = (baseEntry?.get("custom_action_param") as? JsonObject) ?: JsonObject(emptyMap())
        var combined = if (baseCustomParam.isNotEmpty()) {
            JsonObject(
                mapOf(
                    entryNode to JsonObject(mapOf("custom_action_param" to baseCustomParam)),
                ),
            )
        } else {
            JsonObject(emptyMap())
        }
        for (patch in mergedOverrides) {
            combined = deepMergeObjects(combined, patch)
        }
        val stampOnlyPatch = JsonObject(
            mapOf(
                entryNode to JsonObject(
                    mapOf(
                        "custom_action_param" to JsonObject(mapOf(PETIT_STAMP_PARAM_KEY to stampObj)),
                    ),
                ),
            ),
        )
        combined = deepMergeObjects(combined, stampOnlyPatch)
        return listOf(canonicalizeObject(combined))
    }

    fun isConfigAckLine(line: String): Boolean {
        val trimmed = line.trimStart()
        return trimmed.startsWith(PETIT_CONFIG_ACK_PREFIX) &&
            trimmed.length > PETIT_CONFIG_ACK_PREFIX.length &&
            trimmed[PETIT_CONFIG_ACK_PREFIX.length].isWhitespace()
    }

    fun parseConfigAckLine(line: String): PiConfigAck? {
        val trimmed = line.trim()
        if (!isConfigAckLine(trimmed)) return null
        val payload = trimmed.substring(PETIT_CONFIG_ACK_PREFIX.length).trim()
        if (payload.isEmpty()) return null
        return runCatching { canonicalJson.decodeFromString(PiConfigAck.serializer(), payload) }.getOrNull()
    }

    fun deepMergeObjects(base: JsonObject, overlay: JsonObject): JsonObject {
        if (base.isEmpty()) return overlay
        val out = LinkedHashMap<String, JsonElement>(base.size + overlay.size)
        out.putAll(base)
        for ((k, v) in overlay) {
            val prev = out[k]
            out[k] = if (prev is JsonObject && v is JsonObject) {
                deepMergeObjects(prev, v)
            } else {
                v
            }
        }
        return JsonObject(out)
    }

    private fun stripNonSemanticFields(obj: JsonObject): JsonObject =
        JsonObject(
            obj.entries
                .filterNot { (key, _) -> key in EXCLUDED_SEMANTIC_KEYS }
                .associate { (k, v) -> k to v },
        )

    /** 与 C++ `telemetry_redact.cpp` 逐规则 1:1 一致的递归语义字段脱敏（统一委托 [UnifiedRedactor]）。 */
    internal fun sanitizeSensitiveSemanticFields(obj: JsonObject): JsonObject =
        UnifiedRedactor.sanitizeSemanticJsonObject(obj)

    private fun buildGenericSemanticSubset(action: String, requestedClean: JsonObject): JsonObject {
        val fields = linkedMapOf<String, JsonElement>()
        for ((k, v) in requestedClean) {
            fields[k] = canonicalizeElement(v)
        }
        fields["action"] = JsonPrimitive(action)
        fields["schema_version"] = JsonPrimitive(CONFIG_ACK_SCHEMA_VERSION)
        return canonicalizeObject(JsonObject(fields))
    }

    private fun parseStrictBoolean(element: JsonElement?): Boolean? {
        val primitive = element as? JsonPrimitive ?: return null
        if (primitive is JsonNull || primitive.isString) return null
        return when (primitive.content) {
            "true" -> true
            "false" -> false
            else -> null
        }
    }

    private fun parseStrictString(element: JsonElement?): String? {
        val primitive = element as? JsonPrimitive ?: return null
        if (primitive is JsonNull || !primitive.isString) return null
        return primitive.content
    }

    private fun isStrictJsonNumber(element: JsonElement?): Boolean {
        val primitive = element as? JsonPrimitive ?: return false
        if (primitive is JsonNull || primitive.isString) return false
        if (primitive.content == "true" || primitive.content == "false") return false
        return primitive.doubleOrNull?.isFinite() == true
    }

    private fun parseStrictIntInRange(
        element: JsonElement?,
        field: String,
        min: Int,
        max: Int,
        action: String,
        requestedClean: JsonObject,
    ): Int? {
        if (!isStrictJsonNumber(element)) return null
        val primitive = element as JsonPrimitive
        val asLong = primitive.longOrNull ?: return null
        if (asLong < min || asLong > max) return null
        return asLong.toInt()
    }

    private fun rejectedIntResult(
        element: JsonElement?,
        field: String,
        min: Int,
        max: Int,
        action: String,
        requestedClean: JsonObject,
    ): PiNormalizedConfigResult.Rejected {
        if (!isStrictJsonNumber(element) || (element as? JsonPrimitive)?.longOrNull == null) {
            return rejected(
                action,
                PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
                "field '$field' must be integer JSON number, got $element",
                requestedClean,
            )
        }
        return rejected(
            action,
            PiConfigErrorCode.CONFIG_OUT_OF_RANGE,
            "field '$field' value $element out of range [$min, $max]",
            requestedClean,
        )
    }

    private fun parseStrictDoubleInRange(
        element: JsonElement?,
        min: Double,
        max: Double,
    ): Double? {
        if (!isStrictJsonNumber(element)) return null
        val value = (element as JsonPrimitive).doubleOrNull ?: return null
        if (value < min || value > max) return null
        return value
    }

    private fun rejectedDoubleResult(
        element: JsonElement?,
        field: String,
        min: Double,
        max: Double,
        action: String,
        requestedClean: JsonObject,
    ): PiNormalizedConfigResult.Rejected {
        if (!isStrictJsonNumber(element)) {
            return rejected(
                action,
                PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
                "field '$field' must be finite JSON number, got $element",
                requestedClean,
            )
        }
        return rejected(
            action,
            PiConfigErrorCode.CONFIG_OUT_OF_RANGE,
            "field '$field' value $element out of range [$min, $max]",
            requestedClean,
        )
    }

    private fun rejected(
        action: String,
        errorCode: String,
        detail: String,
        requestedClean: JsonObject,
    ): PiNormalizedConfigResult.Rejected = PiNormalizedConfigResult.Rejected(
        action = action,
        errorCode = errorCode,
        detail = detail,
        requestedValues = canonicalizeObject(requestedClean),
    )

    /** 对齐 C++ `std::lround` 对非负数的半值向上取整，消除跨端临界秒数偏差。 */
    private fun roundHalfAwayFromZero(value: Double): Int = floor(value + 0.5).toInt()

    private fun canonicalizeObject(obj: JsonObject): JsonObject =
        JsonObject(obj.entries.sortedBy { it.key }.associate { it.key to canonicalizeElement(it.value) })

    private fun canonicalizeElement(el: JsonElement): JsonElement = when (el) {
        is JsonObject -> canonicalizeObject(el)
        is JsonArray -> JsonArray(el.map(::canonicalizeElement))
        is JsonPrimitive -> canonicalizePrimitive(el)
    }

    /**
     * 与 C++ `json_lite.cpp` `JsonValue::dump()` 逐字节对齐数字规范化：
     * - 整数值有限浮点（如 `0.0`、`32.0`、`1.0`、`2.0`、`-0.0`）归一为紧凑整数；
     * - 非整数有限浮点按 C `%.15g` 语义去尾零规范化，消除跨端通用 `semanticHash` 假失配。
     */
    private fun canonicalizePrimitive(el: JsonPrimitive): JsonPrimitive {
        if (el is JsonNull || el.isString) return el
        val raw = el.content
        if (raw == "true" || raw == "false") return el
        el.longOrNull?.let { return JsonPrimitive(it) }
        val value = el.doubleOrNull ?: return el
        if (!value.isFinite()) return JsonNull
        val rounded = round(value)
        if (abs(value - rounded) < 1e-12 && abs(rounded) < MAX_EXACT_DOUBLE_INT) {
            return JsonPrimitive(rounded.toLong())
        }
        val formatted = formatFiniteDoubleLikeCpp(value)
        return (runCatching { canonicalJson.parseToJsonElement(formatted) }.getOrNull() as? JsonPrimitive)
            ?: JsonPrimitive(value)
    }

    private fun formatFiniteDoubleLikeCpp(value: Double): String {
        val raw = String.format(Locale.US, "%.15g", value)
        val expIdx = raw.indexOfAny(charArrayOf('e', 'E'))
        if (expIdx >= 0) {
            val mantissa = trimTrailingFractionZeros(raw.substring(0, expIdx))
            val exponent = raw.substring(expIdx).lowercase(Locale.ROOT)
            return mantissa + exponent
        }
        return trimTrailingFractionZeros(raw)
    }

    private fun trimTrailingFractionZeros(num: String): String {
        if ('.' !in num) return num
        var end = num.length
        while (end > 0 && num[end - 1] == '0') {
            end--
        }
        if (end > 0 && num[end - 1] == '.') {
            end--
        }
        return if (end == 0 || (end == 1 && num[0] == '-')) "0" else num.substring(0, end)
    }

    internal fun sha256Hex(payload: String): String {
        val digest = MessageDigest.getInstance("SHA-256")
            .digest(payload.toByteArray(StandardCharsets.UTF_8))
        return buildString(digest.size * 2) {
            for (b in digest) {
                append(String.format("%02x", b))
            }
        }
    }

    private val WHOLE_OBJECT_PARAM_KEYS = listOf(
        "custom_action_param",
        "custom_recognition_param",
    )
}
