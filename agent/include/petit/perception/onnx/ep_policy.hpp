#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>

#include "petit/common/runtime/error.hpp"
#include "petit/common/runtime/log.hpp"
#include "petit/common/runtime/telemetry.hpp"

namespace petit {

// 统一推理执行后端策略：Auto（极速模型 NCNN 优先 + 经典模型防自旋 CPU）、Ncnn（显式 NCNN 极速优先）与 Cpu（纯 ORT CPU）。
// 历史已下线配置值 "nnapi" / "xnnpack" 在解析层静默归一化为 Auto。
enum class InferenceEp : std::uint8_t {
    Auto = 0,
    Cpu = 1,
    Ncnn = 2,
};

// 解析 "auto" / "ncnn" / "cpu"（大小写不敏感，去首尾空白；历史值 "nnapi" / "xnnpack" 及未知值归一化为 Auto）。
[[nodiscard]] InferenceEp parse_inference_ep(std::string_view text) noexcept;
[[nodiscard]] const char* inference_ep_to_string(InferenceEp ep) noexcept;
// 映射到 MaaFramework v6.0.0 MaaInferenceExecutionProviderEnum（Auto=0, CPU=1；Ncnn 仅用于自研视觉，框架 OCR 仍走 Auto/CPU 策略）。
[[nodiscard]] std::int32_t inference_ep_to_maa_value(InferenceEp ep) noexcept;
// 从 PETIT_INFERENCE_EP 环境变量读取配置（默认 Auto）。
[[nodiscard]] InferenceEp read_inference_ep_from_env() noexcept;

// 解析下发给 MaaFramework MaaResOption_InferenceExecutionProvider 的生效方案：
// 当本端处于默认纯 CPU 策略（local_auto_uses_cpu == true）或显式指定 Cpu 时，
// 强制显式下发 CPU(1)（skip_auto=false），彻底消除 MaaFramework 默认 Auto(0) 在 Android 误选慢 3-11x NNAPI 的隐患。
struct MaaEpDispatchPlan {
    InferenceEp effective_ep = InferenceEp::Cpu;
    std::int32_t maa_ep_value = 1;
    bool skip_auto = false;
};
[[nodiscard]] MaaEpDispatchPlan resolve_maa_ep_dispatch_plan(InferenceEp requested_ep,
                                                             bool local_auto_uses_cpu = true) noexcept;

// 推理会话当前实际激活的执行后端。
enum class ActiveExecutionProvider : std::uint8_t {
    Cpu = 0,
    Xnnpack = 1,
    Ncnn = 2,
    BuiltinTiny = 3,
};

[[nodiscard]] const char* active_ep_to_string(ActiveExecutionProvider ep) noexcept;
[[nodiscard]] const char* active_ep_to_upper_string(ActiveExecutionProvider ep) noexcept;
[[nodiscard]] ActiveExecutionProvider parse_active_ep(
    std::string_view text,
    ActiveExecutionProvider fallback = ActiveExecutionProvider::Xnnpack) noexcept;

// 解析实验性手游极速模型灰度开关（"1" / "true" / "on" 大小写不敏感开启，其余严格默认 false）。
[[nodiscard]] bool parse_experimental_mobile_models_flag(std::string_view text) noexcept;
// 从 PETIT_EXPERIMENTAL_MOBILE_MODELS 环境变量读取灰度开关（默认 false）。
[[nodiscard]] bool read_experimental_mobile_models_from_env() noexcept;

// 解析 NCNN 计算精度开关（默认 true = 自动 FP16 优先 + 探针失败回退 FP32-safe；
// "0" / "false" / "off" / "disable" / "disabled" / "fp32" 显式关闭 FP16 直走 FP32 兼容模式）。
[[nodiscard]] bool parse_ncnn_fp16_flag(std::string_view text) noexcept;
// 从 PETIT_NCNN_FP16 环境变量读取 NCNN FP16 开关（默认 true）。
[[nodiscard]] bool read_ncnn_fp16_from_env() noexcept;

namespace perception::onnx {

// 供日志输出的错误文本脱敏与 UTF-8 安全单行截断辅助。
[[nodiscard]] std::string sanitize_and_truncate_ep_error(std::string_view raw, std::size_t max_bytes = 240u);

// 模型加载单次耗时与复用遥测（附加到 model_ep_status 结构化指标事件）。
struct ModelLoadTelemetry {
    double load_ms = 0.0;
    double session_ms = 0.0;
    bool reused = false;
};

// 全局模型诊断与 5s 限流上报中心。
class ModelDiagnostics {
public:
    static ModelDiagnostics& instance();

    void set_emitter(common::ProtocolEmitter emitter);
    void clear_emitter();
    [[nodiscard]] common::ProtocolEmitter emitter_copy() const;

    void emit_log(common::LogLevel level, std::string_view message) const;
    static void emit_log_with_emitter(const common::ProtocolEmitter& emitter,
                                      common::LogLevel level,
                                      std::string_view message);

    void report_model_error(std::string_view model_id,
                            ErrorCode code,
                            std::string_view detail,
                            double now_s = -1.0);

    static void emit_ep_fallback(const common::ProtocolEmitter& emitter,
                                 std::string_view model_id,
                                 InferenceEp requested_ep,
                                 ActiveExecutionProvider active_ep,
                                 std::string_view reason);

    static void emit_ep_summary(const common::ProtocolEmitter& emitter,
                                std::string_view model_id,
                                InferenceEp requested_ep,
                                ActiveExecutionProvider active_ep,
                                int intra_threads,
                                std::string_view filename,
                                const ModelLoadTelemetry* load_telemetry = nullptr);

    void emit_ep_summary(std::string_view model_id,
                         InferenceEp requested_ep,
                         ActiveExecutionProvider active_ep,
                         int intra_threads,
                         std::string_view filename,
                         const ModelLoadTelemetry* load_telemetry = nullptr) const;

    void reset_rate_limiter_for_tests();

private:
    struct InFlightGuard;

    ModelDiagnostics() = default;

    mutable std::mutex emitter_mu_;
    mutable std::condition_variable emitter_cv_;
    mutable std::size_t in_flight_callbacks_ = 0;
    common::ProtocolEmitter emitter_{};
    common::LogRateLimiter rate_limiter_{5.0};
};

} // namespace perception::onnx

} // namespace petit
