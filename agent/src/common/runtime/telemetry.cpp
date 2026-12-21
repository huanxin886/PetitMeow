#include "petit/common/runtime/telemetry.hpp"

#include <array>
#include <string>
#include <utility>

#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/sha256.hpp"

namespace petit::common {

namespace {

std::string read_stamp_str(const JsonValue& stamp,
                           std::string_view camel_key,
                           std::string_view snake_key) {
    if (const JsonValue* v = stamp.find(camel_key); v != nullptr && v->is_string()) {
        return v->as_string();
    }
    if (const JsonValue* v = stamp.find(snake_key); v != nullptr && v->is_string()) {
        return v->as_string();
    }
    return {};
}

// 敏感字段在 CONFIG_ACK 中统一脱敏，杜绝明文星码/兑换码进入 stdout 或 SQLite。
bool is_sensitive_generic_semantic_key(std::string_view key) noexcept {
    return key == "star_code" || key == "visit_star_code" ||
           key == "custom_codes" || key == "online_codes" || key == "skip_codes";
}

JsonValue sanitize_generic_semantic_value(std::string_view key, JsonValue value) {
    if (is_sensitive_generic_semantic_key(key) && value.is_string() && !value.as_string().empty()) {
        return JsonValue(std::string("[REDACTED_SECRET]"));
    }
    return value;
}

std::string summarize_applied_params(std::string_view action_name, const JsonValue& root_obj) {
    std::string out(action_name);
    if (!root_obj.is_object()) {
        return out;
    }
    bool first = true;
    for (const auto& [k, v] : root_obj.as_object()) {
        if (k == kPetitStampJsonKey) {
            continue;
        }
        const JsonValue safe_v = sanitize_generic_semantic_value(k, v);
        out += first ? ":" : ",";
        first = false;
        out += k;
        out += "=";
        if (safe_v.is_string()) {
            out += safe_v.as_string();
        } else {
            out += safe_v.dump();
        }
    }
    return out;
}

// 与 Kotlin PiPipelineDeepMerger.EXCLUDED_SEMANTIC_KEYS 逐字对齐（18 键）。
bool is_excluded_generic_semantic_key(std::string_view key) noexcept {
    static constexpr std::array<std::string_view, 18> kExcludedKeys = {
        "_petit_stamp",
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
    };
    for (const auto excluded : kExcludedKeys) {
        if (key == excluded) {
            return true;
        }
    }
    return false;
}

JsonValue canonicalize_generic_json_value(const JsonValue& value) {
    if (value.is_object()) {
        JsonValue out = JsonValue::object();
        for (const auto& [k, v] : value.as_object()) {
            out.set(k, canonicalize_generic_json_value(v));
        }
        return out;
    }
    if (value.is_array()) {
        JsonValue out = JsonValue::array();
        for (const auto& item : value.as_array()) {
            out.push_back(canonicalize_generic_json_value(item));
        }
        return out;
    }
    return value;
}

} // namespace

bool is_protocol_line(std::string_view line) noexcept {
    return starts_with(line, kPrefixMetric) ||
           starts_with(line, kPrefixShot) ||
           starts_with(line, kPrefixGallery) ||
           starts_with(line, kPrefixConfigAck) ||
           starts_with(line, kPrefixTaskResult) ||
           starts_with(line, kPrefixRisk);
}

void ProtocolEmitter::emit_raw_line(std::string_view line) const {
    if (!sink_ || line.empty()) {
        return;
    }
    const std::string clean = sanitize_single_line(line);
    if (!clean.empty()) {
        sink_(clean);
    }
}

void ProtocolEmitter::emit_prefixed(std::string_view prefix, std::string_view payload) const {
    if (!sink_) {
        return;
    }
    const std::string clean = sanitize_single_line(payload);
    std::string line;
    line.reserve(prefix.size() + clean.size());
    line.append(prefix);
    line.append(clean);
    sink_(line);
}

void ProtocolEmitter::emit_task_result(std::string_view json_payload) const {
    emit_prefixed(kPrefixTaskResult, json_payload);
}

void ProtocolEmitter::emit_task_result_json(const JsonValue& payload) const {
    emit_prefixed(kPrefixTaskResult, payload.dump());
}

void ProtocolEmitter::emit_metric(std::string_view json_payload) const {
    emit_prefixed(kPrefixMetric, json_payload);
}

void ProtocolEmitter::emit_metric_json(const JsonValue& payload) const {
    emit_prefixed(kPrefixMetric, payload.dump());
}

void ProtocolEmitter::emit_shot(std::string_view payload) const {
    emit_prefixed(kPrefixShot, payload);
}

void ProtocolEmitter::emit_gallery(std::string_view payload) const {
    emit_prefixed(kPrefixGallery, payload);
}

void ProtocolEmitter::emit_config_ack(std::string_view json_payload) const {
    emit_prefixed(kPrefixConfigAck, json_payload);
}

void ProtocolEmitter::emit_config_ack_json(const JsonValue& payload) const {
    emit_prefixed(kPrefixConfigAck, payload.dump());
}

void ProtocolEmitter::emit_risk(std::string_view category, std::string_view detail) const {
    const std::string_view eff_cat = category.empty() ? std::string_view("explicit_risk") : category;
    std::string body(eff_cat);
    if (!detail.empty()) {
        body.append(": ");
        body.append(sanitize_single_line(detail));
    }
    emit_prefixed(kPrefixRisk, body);
}

TaskMaturity action_maturity(std::string_view action_name) noexcept {
    // 明确声明全部 37 个已注册 Action 的成熟度（对齐 REFACTOR_BLUEPRINT.md §5）。
    if (action_name == "PetitAlbumSync" ||
        action_name == "PetitInlandLakeFishing" ||
        action_name == "PetitCoastalPickup" ||
        action_name == "PetitIslandMapInit" ||
        action_name == "PetitIslandMapUpdate" ||
        action_name == "PetitAutoWoodcutting" ||
        action_name == "PetitCustomSequence") {
        return TaskMaturity::New;
    }
    if (action_name == "PetitExtendedDaily" ||
        action_name == "PetitInspectUI" ||
        action_name == "PetitCoastalMicroStep" ||
        action_name == "PetitPlanetBlueprintBuild") {
        return TaskMaturity::Experimental;
    }
    if (action_name == "PetitStartGame" ||
        action_name == "PetitClaimMail" ||
        action_name == "PetitClaimEvents" ||
        action_name == "PetitClaimFootprints" ||
        action_name == "PetitClaimEncyclopedia" ||
        action_name == "PetitClaimBazaarDaily" ||
        action_name == "PetitVisitStarCode" ||
        action_name == "PetitRedeemCodes" ||
        action_name == "PetitNpcChat" ||
        action_name == "PetitFixedFishing" ||
        action_name == "PetitCoastalFishing" ||
        action_name == "PetitRiverFishing" ||
        action_name == "PetitBazaarBridgeFishing" ||
        action_name == "PetitExplorationAssist" ||
        action_name == "PetitAutoCooking" ||
        action_name == "PetitAssistCrafting" ||
        action_name == "PetitShopBulkBuy" ||
        action_name == "PetitAutoPickup" ||
        action_name == "PetitAutoBugCatch" ||
        action_name == "PetitAutoTongs" ||
        action_name == "PetitAutoRhythm" ||
        action_name == "PetitAutoReel" ||
        action_name == "PetitAutoEat" ||
        action_name == "PetitAutoDialogue" ||
        action_name == "PetitAutoNavigate" ||
        action_name == "PetitAutoRecovery") {
        return TaskMaturity::Stable;
    }
    return TaskMaturity::Experimental;
}

std::string format_task_result_json(const TaskResultPayload& p) {
    JsonValue obj = JsonValue::object();
    obj.set("schemaVersion", p.schema_version);
    obj.set("executionId", p.execution_id);
    obj.set("taskInstanceId", p.task_instance_id);
    obj.set("taskAttempt", p.task_attempt);
    obj.set("displayGeneration", p.display_generation);
    obj.set("action", p.action);
    // 同时输出 ok/success、error_code/errorCode、stage/lastStage、detail/message，
    // 兼顾 Kotlin 既有 AgentTaskResultWire 反序列化与 M1 统一观测 Schema。
    obj.set("ok", p.ok);
    obj.set("success", p.ok);
    const std::string outcome = !p.outcome.empty()
                                    ? p.outcome
                                    : (p.ok ? std::string("SUCCEEDED")
                                            : (p.stop_requested ? std::string("CANCELLED")
                                                                : std::string("FAILED")));
    obj.set("outcome", outcome);
    std::string err_str;
    if (!p.error_code_override.empty()) {
        err_str = p.error_code_override;
    } else if (p.error_code != ErrorCode::None) {
        err_str = std::string(error_code_to_string(p.error_code));
    } else if (!p.ok) {
        err_str = std::string(error_code_to_string(
            p.stop_requested ? ErrorCode::TaskCancelled : ErrorCode::TaskInternalError));
    }
    obj.set("error_code", err_str);
    if (err_str.empty()) {
        obj.set("errorCode", nullptr);
    } else {
        obj.set("errorCode", err_str);
    }
    const std::string stage = p.stage.empty() ? (p.ok ? std::string("completed") : std::string("failed")) : p.stage;
    obj.set("stage", stage);
    obj.set("lastStage", stage);
    obj.set("maturity", std::string(task_maturity_to_string(p.maturity)));
    const std::string clean_detail = sanitize_single_line(p.detail);
    obj.set("detail", clean_detail);
    obj.set("message", clean_detail);
    obj.set("elapsedMs", p.elapsed_ms < 0 ? std::int64_t{0} : p.elapsed_ms);
    obj.set("stopRequested", p.stop_requested);
    if (p.repeat_count > 1) {
        obj.set("repeat_count", p.repeat_count);
        obj.set("repeatCount", p.repeat_count);
    }
    obj.set("is_fallback", p.is_fallback);
    obj.set("isFallback", p.is_fallback);
    return obj.dump();
}

std::optional<std::string> format_pi_config_ack_line(std::string_view action_name,
                                                     std::string_view custom_action_param_json,
                                                     bool ort_allow_spinning_disabled) {
    if (custom_action_param_json.empty()) {
        return std::nullopt;
    }
    const auto parsed = parse_json(custom_action_param_json);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return std::nullopt;
    }
    const JsonValue* stamp = parsed.value.find(kPetitStampJsonKey);
    if (stamp == nullptr || !stamp->is_object()) {
        return std::nullopt;
    }

    const std::string session_id = read_stamp_str(*stamp, "sessionId", "session_id");
    const std::string task_name = read_stamp_str(*stamp, "taskName", "task_name");
    const std::string config_hash = read_stamp_str(*stamp, "configHash", "config_hash");
    if (session_id.empty() || task_name.empty() || config_hash.empty()) {
        return std::nullopt;
    }

    JsonValue ack = JsonValue::object();
    ack.set("sessionId", session_id);
    ack.set("taskName", task_name);
    ack.set("appliedConfigHash", config_hash);
    ack.set("ortAllowSpinningDisabled", ort_allow_spinning_disabled);
    ack.set("appliedSummary", summarize_applied_params(action_name, parsed.value));
    return std::string(kPrefixConfigAck) + ack.dump();
}

bool emit_pi_config_ack_if_present(const ProtocolEmitter& emitter,
                                   std::string_view action_name,
                                   std::string_view custom_action_param_json,
                                   bool ort_allow_spinning_disabled) {
    const auto line = format_pi_config_ack_line(action_name, custom_action_param_json, ort_allow_spinning_disabled);
    if (!line.has_value()) {
        return false;
    }
    emitter.emit_raw_line(*line);
    return true;
}

GenericConfigAckV2Result evaluate_generic_config_ack_v2(std::string_view action_name,
                                                        std::string_view custom_action_param_json,
                                                        bool ort_allow_spinning_disabled) {
    GenericConfigAckV2Result result{};
    if (custom_action_param_json.empty()) {
        return result;
    }
    const auto parsed = parse_json(custom_action_param_json);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return result;
    }
    const JsonValue* stamp = parsed.value.find(kPetitStampJsonKey);
    if (stamp == nullptr || !stamp->is_object()) {
        return result;
    }

    const std::string session_id = read_stamp_str(*stamp, "sessionId", "session_id");
    const std::string task_name = read_stamp_str(*stamp, "taskName", "task_name");
    const std::string config_hash = read_stamp_str(*stamp, "configHash", "config_hash");
    if (session_id.empty() || task_name.empty() || config_hash.empty()) {
        return result;
    }

    result.has_stamp = true;
    const std::string task_instance_id = read_stamp_str(*stamp, "taskInstanceId", "task_instance_id");
    const std::string stamp_action = read_stamp_str(*stamp, "action", "action");
    const std::string eff_action = stamp_action.empty() ? std::string(action_name) : stamp_action;
    const std::string expected_sem_hash = read_stamp_str(*stamp, "semanticHash", "semantic_hash");
    int sequence = 0;
    if (const JsonValue* seq_v = stamp->find("sequence"); seq_v != nullptr && seq_v->is_number()) {
        sequence = seq_v->as_int(0);
    }

    JsonValue actual = JsonValue::object();
    std::string summary = eff_action;
    bool first = true;
    for (const auto& [k, v] : parsed.value.as_object()) {
        if (is_excluded_generic_semantic_key(k)) {
            continue;
        }
        JsonValue canon_v =
            sanitize_generic_semantic_value(k, canonicalize_generic_json_value(v));
        summary += first ? ":" : ",";
        first = false;
        summary += k + "=" + (canon_v.is_string() ? canon_v.as_string() : canon_v.dump());
        actual.set(k, std::move(canon_v));
    }
    // 后置写入 action 与 schema_version，确保与 Kotlin buildGenericSemanticSubset 覆写优先级一致。
    actual.set("action", eff_action);
    actual.set("schema_version", 2);

    result.semantic_hash = sha256_hex_lower(actual.dump());
    if (!expected_sem_hash.empty() && expected_sem_hash != result.semantic_hash) {
        result.accepted = false;
        result.reject_code = "CONFIG_SEMANTIC_HASH_MISMATCH";
        result.reject_reason = "Agent generic semanticHash mismatch: expected=" + expected_sem_hash +
                               ", actual=" + result.semantic_hash;
    }

    JsonValue ack = JsonValue::object();
    ack.set("schemaVersion", 2);
    ack.set("sessionId", session_id);
    ack.set("taskInstanceId", task_instance_id);
    ack.set("taskName", task_name);
    ack.set("action", eff_action);
    ack.set("sequence", sequence);
    ack.set("appliedConfigHash", config_hash);
    ack.set("semanticHash", result.semantic_hash);
    ack.set("ortAllowSpinningDisabled", ort_allow_spinning_disabled);
    ack.set("accepted", result.accepted);
    ack.set("rejectCode", result.reject_code);
    ack.set("rejectReason", result.reject_reason);
    ack.set("actualValues", std::move(actual));
    ack.set("appliedSummary", std::move(summary));
    result.ack_line = std::string(kPrefixConfigAck) + ack.dump();
    return result;
}

bool emit_generic_config_ack_v2_if_present(const ProtocolEmitter& emitter,
                                           std::string_view action_name,
                                           std::string_view custom_action_param_json,
                                           bool ort_allow_spinning_disabled) {
    const GenericConfigAckV2Result res =
        evaluate_generic_config_ack_v2(action_name, custom_action_param_json, ort_allow_spinning_disabled);
    if (res.has_stamp && !res.ack_line.empty()) {
        emitter.emit_raw_line(res.ack_line);
    }
    return res.accepted;
}

} // namespace petit::common
