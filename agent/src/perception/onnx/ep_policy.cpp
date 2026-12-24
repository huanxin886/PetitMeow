#include "petit/perception/onnx/ep_policy.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>

#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"

namespace petit {

InferenceEp parse_inference_ep(std::string_view text) noexcept {
    const std::string_view trimmed = common::trim_ascii_view(text);
    if (trimmed.empty()) {
        return InferenceEp::Auto;
    }
    const std::string low = common::to_lower_ascii(trimmed);
    if (low == "cpu") return InferenceEp::Cpu;
    // 历史配置值（nnapi / xnnpack / ncnn）与未知值统一归一化为 Auto（XNNPACK -> CPU）。
    return InferenceEp::Auto;
}

const char* inference_ep_to_string(InferenceEp ep) noexcept {
    switch (ep) {
    case InferenceEp::Cpu: return "cpu";
    case InferenceEp::Auto:
    default: return "auto";
    }
}

std::int32_t inference_ep_to_maa_value(InferenceEp ep) noexcept {
    // 严格对应 MaaDef.h MaaInferenceExecutionProviderEnum（Auto=0, CPU=1）。
    return (ep == InferenceEp::Cpu) ? 1 : 0;
}

InferenceEp read_inference_ep_from_env() noexcept {
    const char* raw = std::getenv("PETIT_INFERENCE_EP");
    if (raw == nullptr || raw[0] == '\0') {
        return InferenceEp::Auto;
    }
    return parse_inference_ep(raw);
}

const char* active_ep_to_string(ActiveExecutionProvider ep) noexcept {
    switch (ep) {
    case ActiveExecutionProvider::Xnnpack: return "xnnpack";
    case ActiveExecutionProvider::Cpu:
    default: return "cpu";
    }
}

const char* active_ep_to_upper_string(ActiveExecutionProvider ep) noexcept {
    switch (ep) {
    case ActiveExecutionProvider::Xnnpack: return "XNNPACK";
    case ActiveExecutionProvider::Cpu:
    default: return "CPU";
    }
}

ActiveExecutionProvider parse_active_ep(std::string_view text, ActiveExecutionProvider fallback) noexcept {
    const std::string_view trimmed = common::trim_ascii_view(text);
    if (trimmed.empty()) {
        return fallback;
    }
    const std::string low = common::to_lower_ascii(trimmed);
    if (low == "cpu") return ActiveExecutionProvider::Cpu;
    if (low == "xnnpack") return ActiveExecutionProvider::Xnnpack;
    return fallback;
}

namespace perception::onnx {
namespace {

double steady_now_seconds() noexcept {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

double round3(double v) noexcept {
    if (!std::isfinite(v)) return 0.0;
    return std::round(v * 1000.0) / 1000.0;
}

} // namespace

std::string sanitize_and_truncate_ep_error(std::string_view raw, std::size_t max_bytes) {
    if (raw.empty()) {
        return {};
    }
    const std::string single = common::sanitize_single_line(raw);
    const std::string redacted = common::sanitize_sensitive_text(single);
    const std::string_view trimmed = common::trim_ascii_view(redacted);
    if (trimmed.empty()) {
        return {};
    }
    const std::size_t limit = std::max<std::size_t>(16u, max_bytes);
    if (trimmed.size() <= limit) {
        return std::string(trimmed);
    }
    // 避开在 UTF-8 多字节字符中间截断：回退尾部所有 continuation bytes (10xxxxxx)。
    std::size_t cut = limit;
    while (cut > 0u && (static_cast<unsigned char>(trimmed[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    std::string out(trimmed.substr(0u, cut));
    out.append("...");
    return out;
}

ModelDiagnostics& ModelDiagnostics::instance() {
    static ModelDiagnostics inst;
    return inst;
}

void ModelDiagnostics::set_emitter(common::ProtocolEmitter emitter) {
    std::lock_guard<std::mutex> lock(emitter_mu_);
    emitter_ = std::move(emitter);
}

void ModelDiagnostics::clear_emitter() {
    std::lock_guard<std::mutex> lock(emitter_mu_);
    emitter_ = common::ProtocolEmitter{};
}

common::ProtocolEmitter ModelDiagnostics::emitter_copy() const {
    std::lock_guard<std::mutex> lock(emitter_mu_);
    return emitter_;
}

void ModelDiagnostics::report_model_error(std::string_view model_id,
                                          ErrorCode code,
                                          std::string_view detail,
                                          double now_s) {
    const double ts = (now_s >= 0.0 && std::isfinite(now_s)) ? now_s : steady_now_seconds();
    const auto emitter = emitter_copy();
    if (!emitter.valid()) {
        std::string msg;
        msg.reserve(model_id.size() + detail.size() + 48u);
        msg.append("model=");
        msg.append(model_id);
        msg.append(" error_code=");
        msg.append(error_code_to_string(code));
        if (!detail.empty()) {
            msg.append(" detail=");
            msg.append(detail);
        }
        (void)common::Logger::instance().log_rate_limited(
            common::LogLevel::Warn, "petit-onnx", model_id, code, msg, ts, /*to_stderr=*/true);
        return;
    }
    const auto decision = rate_limiter_.check(model_id, code, ts);
    if (!decision.emit) {
        return;
    }
    JsonValue obj = JsonValue::object();
    obj.set("event", "model_error");
    obj.set("model", std::string(model_id));
    obj.set("error_code", std::string(error_code_to_string(code)));
    obj.set("detail", std::string(detail));
    obj.set("repeat_count", decision.repeat_count);
    emitter.emit_metric_json(obj);
}

void ModelDiagnostics::emit_ep_fallback(const common::ProtocolEmitter& emitter,
                                        std::string_view model_id,
                                        InferenceEp requested_ep,
                                        ActiveExecutionProvider active_ep,
                                        std::string_view reason) {
    if (!emitter.valid()) {
        return;
    }
    JsonValue obj = JsonValue::object();
    obj.set("event", "model_ep_fallback");
    obj.set("error_code", std::string(error_code_to_string(ErrorCode::ModelEpFallback)));
    obj.set("model", std::string(model_id));
    obj.set("requested_ep", inference_ep_to_string(requested_ep));
    obj.set("actual_ep", active_ep_to_string(active_ep));
    obj.set("fallback_reason", std::string(reason));
    obj.set("reason", std::string(reason));
    emitter.emit_metric_json(obj);
}

void ModelDiagnostics::emit_log(common::LogLevel level, std::string_view message) const {
    if (!common::is_log_enabled(level) || message.empty()) {
        return;
    }
    const common::ProtocolEmitter emitter = emitter_copy();
    emit_log_with_emitter(emitter, level, message);
}

void ModelDiagnostics::emit_log_with_emitter(const common::ProtocolEmitter& emitter,
                                             common::LogLevel level,
                                             std::string_view message) {
    if (!common::is_log_enabled(level) || message.empty()) {
        return;
    }
    if (emitter.valid()) {
        emitter.emit_level_log(level, message);
        return;
    }
    common::Logger::instance().log(level, "petit-onnx", message, level == common::LogLevel::Error);
}

void ModelDiagnostics::emit_ep_summary(const common::ProtocolEmitter& emitter,
                                       std::string_view model_id,
                                       InferenceEp requested_ep,
                                       ActiveExecutionProvider active_ep,
                                       int intra_threads,
                                       std::string_view filename,
                                       const ModelLoadTelemetry* load_telemetry) {
    if (!emitter.valid()) {
        return;
    }
    JsonValue obj = JsonValue::object();
    obj.set("event", "model_ep_status");
    obj.set("model", std::string(model_id));
    obj.set("requested_ep", inference_ep_to_string(requested_ep));
    obj.set("actual_ep", active_ep_to_string(active_ep));
    obj.set("intra_threads", intra_threads);
    obj.set("filename", std::string(filename));
    if (load_telemetry != nullptr) {
        obj.set("load_ms", round3(load_telemetry->load_ms));
        obj.set("session_ms", round3(load_telemetry->session_ms));
        obj.set("reused", load_telemetry->reused);
    }
    emitter.emit_metric_json(obj);
}

void ModelDiagnostics::reset_rate_limiter_for_tests() {
    rate_limiter_.clear();
}

} // namespace perception::onnx
} // namespace petit
