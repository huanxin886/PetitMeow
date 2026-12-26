#include "petit/common/runtime/telemetry.hpp"
#include "telemetry_internal.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <utility>

#include "petit/common/runtime/log_context.hpp"
#include "petit/common/runtime/task_descriptor.hpp"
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
        const JsonValue safe_v = detail::sanitize_config_ack_field(k, v);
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

LogLevel parse_emitter_level(std::string_view level) noexcept {
    const std::string_view sv = trim_ascii_view(level);
    if (ieq_ascii(sv, "ok")) {
        return LogLevel::Ok;
    }
    if (ieq_ascii(sv, "dbg")) {
        return LogLevel::Debug;
    }
    return parse_log_level(sv, LogLevel::Info);
}

std::string sanitize_stage_token(std::string_view raw) {
    std::string out;
    out.reserve(std::min<std::size_t>(raw.size(), 48u));
    for (char ch : raw) {
        const auto u = static_cast<unsigned char>(ch);
        const bool ok = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
                        (u >= '0' && u <= '9') || u == '_' || u == '-' || u == '.' || u == ':';
        if (ok) {
            out.push_back(ch);
            if (out.size() >= 48u) {
                break;
            }
        }
    }
    return out;
}

std::string format_log_context_prefix(const LogContextSnapshot& ctx) {
    const bool has_round = (ctx.round_index >= 0);
    const std::string safe_stage = ctx.op_stage.empty() ? std::string{} : sanitize_stage_token(ctx.op_stage);
    const bool has_stage = !safe_stage.empty();
    if (!has_round && !has_stage) {
        return {};
    }
    std::string out = "[ctx";
    if (has_round) {
        out.append(" r=");
        out.append(std::to_string(ctx.round_index));
    }
    if (has_stage) {
        out.append(" s=");
        out.append(safe_stage);
    }
    out.append("] ");
    return out;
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

bool is_level_log_line(std::string_view line) noexcept {
    return starts_with(line, kPrefixDebug) ||
           starts_with(line, kPrefixInfo) ||
           starts_with(line, kPrefixOk) ||
           starts_with(line, kPrefixWarn) ||
           starts_with(line, kPrefixErr);
}

std::string_view level_log_prefix(std::string_view level) noexcept {
    const std::string_view trimmed = trim_ascii_view(level);
    if (ieq_ascii(trimmed, "DEBUG") || ieq_ascii(trimmed, "DBG")) {
        return kPrefixDebug;
    }
    if (ieq_ascii(trimmed, "OK")) {
        return kPrefixOk;
    }
    if (ieq_ascii(trimmed, "WARN") || ieq_ascii(trimmed, "WARNING")) {
        return kPrefixWarn;
    }
    if (ieq_ascii(trimmed, "ERR") || ieq_ascii(trimmed, "ERROR")) {
        return kPrefixErr;
    }
    return kPrefixInfo;
}

bool ProtocolEmitter::is_sensitive_key(std::string_view key) noexcept {
    return is_sensitive_telemetry_key(key);
}

JsonValue ProtocolEmitter::sanitize_json(const JsonValue& payload) {
    return sanitize_telemetry_json(payload);
}

std::string ProtocolEmitter::sanitize_text(std::string_view text) {
    return sanitize_sensitive_text(text);
}

std::string ProtocolEmitter::format_prefixed(std::string_view prefix, std::string_view payload) {
    const std::string clean = sanitize_single_line(payload);
    std::string line;
    line.reserve(prefix.size() + clean.size());
    line.append(prefix);
    line.append(clean);
    return line;
}

std::string ProtocolEmitter::format_task_result(std::string_view json_payload) {
    return format_prefixed(kPrefixTaskResult, detail::sanitize_json_payload_text(json_payload));
}

std::string ProtocolEmitter::format_task_result_json(const JsonValue& payload) {
    return format_prefixed(kPrefixTaskResult, sanitize_telemetry_json(payload).dump());
}

std::string ProtocolEmitter::format_metric(std::string_view json_payload) {
    return format_prefixed(kPrefixMetric, detail::sanitize_json_payload_text(json_payload));
}

std::string ProtocolEmitter::format_metric_json(const JsonValue& payload) {
    return format_prefixed(kPrefixMetric, sanitize_telemetry_json(payload).dump());
}

std::string ProtocolEmitter::format_shot(std::string_view payload) {
    return format_prefixed(kPrefixShot, detail::sanitize_json_payload_text(payload));
}

std::string ProtocolEmitter::format_gallery(std::string_view payload) {
    return format_prefixed(kPrefixGallery, payload);
}

std::string ProtocolEmitter::format_config_ack(std::string_view json_payload) {
    return format_prefixed(kPrefixConfigAck, detail::sanitize_json_payload_text(json_payload));
}

std::string ProtocolEmitter::format_config_ack_json(const JsonValue& payload) {
    return format_prefixed(kPrefixConfigAck, sanitize_telemetry_json(payload).dump());
}

std::string ProtocolEmitter::format_risk(std::string_view category, std::string_view detail_text) {
    const std::string_view eff_cat = category.empty() ? std::string_view("explicit_risk") : category;
    std::string body(eff_cat);
    if (!detail_text.empty()) {
        body.append(": ");
        body.append(sanitize_sensitive_text(sanitize_single_line(detail_text)));
    }
    return format_prefixed(kPrefixRisk, body);
}

std::string ProtocolEmitter::format_level_log(std::string_view level, std::string_view msg) {
    const std::string clean = sanitize_sensitive_text(sanitize_single_line(msg));
    if (clean.empty()) {
        return {};
    }
    return format_prefixed(level_log_prefix(level), clean);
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
    const std::string line = format_prefixed(prefix, payload);
    sink_(line);
}

void ProtocolEmitter::emit_task_result(std::string_view json_payload) const {
    if (!sink_) {
        return;
    }
    sink_(format_task_result(json_payload));
}

void ProtocolEmitter::emit_task_result_json(const JsonValue& payload) const {
    if (!sink_) {
        return;
    }
    sink_(format_task_result_json(payload));
}

void ProtocolEmitter::emit_metric(std::string_view json_payload) const {
    if (!sink_) {
        return;
    }
    sink_(format_metric(json_payload));
}

void ProtocolEmitter::emit_metric_json(const JsonValue& payload) const {
    if (!sink_) {
        return;
    }
    sink_(format_metric_json(payload));
}

void ProtocolEmitter::emit_shot(std::string_view payload) const {
    if (!sink_) {
        return;
    }
    sink_(format_shot(payload));
}

void ProtocolEmitter::emit_gallery(std::string_view payload) const {
    if (!sink_) {
        return;
    }
    sink_(format_gallery(payload));
}

void ProtocolEmitter::emit_config_ack(std::string_view json_payload) const {
    if (!sink_) {
        return;
    }
    sink_(format_config_ack(json_payload));
}

void ProtocolEmitter::emit_config_ack_json(const JsonValue& payload) const {
    if (!sink_) {
        return;
    }
    sink_(format_config_ack_json(payload));
}

void ProtocolEmitter::emit_risk(std::string_view category, std::string_view detail_text) const {
    if (!sink_) {
        return;
    }
    sink_(format_risk(category, detail_text));
}

void ProtocolEmitter::emit_level_log(std::string_view level, std::string_view msg) const {
    emit_level_log(parse_emitter_level(level), msg);
}

void ProtocolEmitter::emit_level_log(LogLevel level, std::string_view msg) const {
    if (!sink_ || !is_log_enabled(level)) {
        return;
    }
    const std::string clean = sanitize_sensitive_text(sanitize_single_line(msg));
    if (clean.empty()) {
        return;
    }
    const std::string_view prefix = level_log_prefix(level);
    const bool attach_ctx =
        (level == LogLevel::Debug || level == LogLevel::Warn || level == LogLevel::Error) &&
        !starts_with(clean, "[ctx ");
    if (attach_ctx) {
        const std::string ctx_hdr = format_log_context_prefix(current_log_context());
        if (!ctx_hdr.empty()) {
            std::string line;
            line.reserve(prefix.size() + ctx_hdr.size() + clean.size());
            line.append(prefix);
            line.append(ctx_hdr);
            line.append(clean);
            sink_(line);
            return;
        }
    }
    sink_(format_prefixed(prefix, clean));
}

TaskMaturity action_maturity(std::string_view action_name) noexcept {
    // 单一权威源：直接复用 L0 kTaskDescriptors（含 PetitStartGame 别名），
    // 消除双表漂移；未入表的内部微动作默认保守回落 Experimental。
    if (const TaskDescriptor* desc = find_task_descriptor_for_action(action_name); desc != nullptr) {
        return desc->maturity;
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
    if (!p.domain.empty()) {
        obj.set("domain", p.domain);
    }
    obj.set("maturity", std::string(task_maturity_to_string(p.maturity)));
    const std::string clean_detail = sanitize_sensitive_text(sanitize_single_line(p.detail));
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
    return ProtocolEmitter::format_prefixed(kPrefixConfigAck, ack.dump());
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
            detail::sanitize_config_ack_field(k, canonicalize_generic_json_value(v));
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
    result.ack_line = ProtocolEmitter::format_prefixed(kPrefixConfigAck, ack.dump());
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
