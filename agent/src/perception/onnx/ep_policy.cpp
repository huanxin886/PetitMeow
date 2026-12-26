#include "petit/perception/onnx/ep_policy.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>

#include "petit/common/runtime/runtime_env.hpp"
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
    if (low == "ncnn") return InferenceEp::Ncnn;
    // 历史已下线配置值（nnapi / xnnpack）与未知值统一归一化为 Auto。
    return InferenceEp::Auto;
}

const char* inference_ep_to_string(InferenceEp ep) noexcept {
    switch (ep) {
    case InferenceEp::Cpu: return "cpu";
    case InferenceEp::Ncnn: return "ncnn";
    case InferenceEp::Auto:
    default: return "auto";
    }
}

std::int32_t inference_ep_to_maa_value(InferenceEp ep) noexcept {
    // 严格对应 MaaDef.h MaaInferenceExecutionProviderEnum（Auto=0, CPU=1）。
    return (ep == InferenceEp::Cpu) ? 1 : 0;
}

InferenceEp read_inference_ep_from_env() noexcept {
    const auto raw = common::get_runtime_env("PETIT_INFERENCE_EP");
    if (!raw.has_value() || raw->empty()) {
        return InferenceEp::Auto;
    }
    return parse_inference_ep(*raw);
}

MaaEpDispatchPlan resolve_maa_ep_dispatch_plan(InferenceEp requested_ep,
                                               bool local_auto_uses_cpu) noexcept {
    if (requested_ep == InferenceEp::Cpu || local_auto_uses_cpu) {
        return MaaEpDispatchPlan{
            InferenceEp::Cpu,
            inference_ep_to_maa_value(InferenceEp::Cpu),
            /*skip_auto=*/false,
        };
    }
    return MaaEpDispatchPlan{
        InferenceEp::Auto,
        inference_ep_to_maa_value(InferenceEp::Auto),
        /*skip_auto=*/true,
    };
}

const char* active_ep_to_string(ActiveExecutionProvider ep) noexcept {
    switch (ep) {
    case ActiveExecutionProvider::Xnnpack: return "xnnpack";
    case ActiveExecutionProvider::Ncnn: return "ncnn";
    case ActiveExecutionProvider::BuiltinTiny: return "builtin_tiny";
    case ActiveExecutionProvider::Cpu:
    default: return "cpu";
    }
}

const char* active_ep_to_upper_string(ActiveExecutionProvider ep) noexcept {
    switch (ep) {
    case ActiveExecutionProvider::Xnnpack: return "XNNPACK";
    case ActiveExecutionProvider::Ncnn: return "NCNN";
    case ActiveExecutionProvider::BuiltinTiny: return "BUILTIN_TINY";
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
    if (low == "ncnn") return ActiveExecutionProvider::Ncnn;
    if (low == "builtin_tiny") return ActiveExecutionProvider::BuiltinTiny;
    return fallback;
}

bool parse_experimental_mobile_models_flag(std::string_view text) noexcept {
    const std::string_view trimmed = common::trim_ascii_view(text);
    if (trimmed.empty()) {
        return false;
    }
    const std::string low = common::to_lower_ascii(trimmed);
    return (low == "1" || low == "true" || low == "on");
}

bool read_experimental_mobile_models_from_env() noexcept {
    const auto raw = common::get_runtime_env("PETIT_EXPERIMENTAL_MOBILE_MODELS");
    if (!raw.has_value() || raw->empty()) {
        return false;
    }
    return parse_experimental_mobile_models_flag(*raw);
}

bool parse_ncnn_fp16_flag(std::string_view text) noexcept {
    const std::string_view trimmed = common::trim_ascii_view(text);
    if (trimmed.empty()) {
        return true;
    }
    const std::string low = common::to_lower_ascii(trimmed);
    if (low == "0" || low == "false" || low == "off" || low == "disable" || low == "disabled" || low == "fp32") {
        return false;
    }
    return true;
}

bool read_ncnn_fp16_from_env() noexcept {
    const auto raw = common::get_runtime_env("PETIT_NCNN_FP16");
    if (!raw.has_value() || raw->empty()) {
        return true;
    }
    return parse_ncnn_fp16_flag(*raw);
}

namespace perception::onnx {
namespace {

thread_local std::size_t tls_in_diag_callback_depth = 0;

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

struct ModelDiagnostics::InFlightGuard {
    const ModelDiagnostics* self = nullptr;
    bool armed = false;

    void arm() noexcept {
        armed = true;
        ++tls_in_diag_callback_depth;
    }

    ~InFlightGuard() noexcept {
        if (!armed || self == nullptr) {
            return;
        }
        if (tls_in_diag_callback_depth > 0) {
            --tls_in_diag_callback_depth;
        }
        std::lock_guard<std::mutex> lock(self->emitter_mu_);
        if (self->in_flight_callbacks_ > 0) {
            --self->in_flight_callbacks_;
        }
        if (self->in_flight_callbacks_ == 0) {
            self->emitter_cv_.notify_all();
        }
    }
};

ModelDiagnostics& ModelDiagnostics::instance() {
    static ModelDiagnostics inst;
    return inst;
}

void ModelDiagnostics::set_emitter(common::ProtocolEmitter emitter) {
    common::ProtocolEmitter old_emitter;
    {
        std::lock_guard<std::mutex> lock(emitter_mu_);
        old_emitter = std::move(emitter_);
        emitter_ = std::move(emitter);
    }
    // 在锁外析构旧回调捕获对象，避免析构器内重入锁。
}

void ModelDiagnostics::clear_emitter() {
    common::ProtocolEmitter old_emitter;
    {
        std::unique_lock<std::mutex> lock(emitter_mu_);
        old_emitter = std::move(emitter_);
        emitter_ = common::ProtocolEmitter{};
        // 若由回调自身重入调用 clear_emitter()，不等待自身在途计数归零以杜绝死锁；
        // 其余线程（如 unregister/rollback）等待全部在途回调结束再返回，消除卸载释放 session 的 UAF。
        if (tls_in_diag_callback_depth == 0) {
            emitter_cv_.wait(lock, [this]() { return in_flight_callbacks_ == 0; });
        }
    }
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
    // 声明顺序保证先析构 emitter 副本，再递减 in_flight_callbacks_ 并唤醒 clear_emitter()，
    // 防止旧回调捕获对象的析构在 clear_emitter() 返回后才执行。
    InFlightGuard guard{this, false};
    common::ProtocolEmitter emitter;
    {
        std::lock_guard<std::mutex> lock(emitter_mu_);
        emitter = emitter_;
        if (emitter.valid()) {
            ++in_flight_callbacks_;
            guard.arm();
        }
    }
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
    InFlightGuard guard{this, false};
    common::ProtocolEmitter emitter;
    {
        std::lock_guard<std::mutex> lock(emitter_mu_);
        emitter = emitter_;
        if (emitter.valid()) {
            ++in_flight_callbacks_;
            guard.arm();
        }
    }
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

void ModelDiagnostics::emit_ep_summary(std::string_view model_id,
                                       InferenceEp requested_ep,
                                       ActiveExecutionProvider active_ep,
                                       int intra_threads,
                                       std::string_view filename,
                                       const ModelLoadTelemetry* load_telemetry) const {
    InFlightGuard guard{this, false};
    common::ProtocolEmitter emitter;
    {
        std::lock_guard<std::mutex> lock(emitter_mu_);
        emitter = emitter_;
        if (emitter.valid()) {
            ++in_flight_callbacks_;
            guard.arm();
        }
    }
    emit_ep_summary(emitter, model_id, requested_ep, active_ep, intra_threads, filename, load_telemetry);
}

void ModelDiagnostics::reset_rate_limiter_for_tests() {
    rate_limiter_.clear();
}

} // namespace perception::onnx
} // namespace petit
