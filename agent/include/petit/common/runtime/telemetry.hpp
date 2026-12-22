#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "petit/common/runtime/error.hpp"
#include "petit/common/runtime/log.hpp"
#include "petit/json_lite.hpp"

namespace petit::common {

// 全部 6 类 C++ <-> Kotlin 机器协议行前缀（单一权威定义，消除多处硬编码）。
inline constexpr std::string_view kPrefixTaskResult = "@@PETIT:TASK_RESULT@@ ";
inline constexpr std::string_view kPrefixMetric = "@@PETIT:METRIC@@ ";
inline constexpr std::string_view kPrefixShot = "@@PETIT:SHOT@@ ";
inline constexpr std::string_view kPrefixGallery = "@@PETIT:GALLERY@@ ";
inline constexpr std::string_view kPrefixConfigAck = "@@PETIT:CONFIG_ACK@@ ";
inline constexpr std::string_view kPrefixRisk = "@@PETIT:RISK@@ ";
inline constexpr std::string_view kPetitStampJsonKey = "_petit_stamp";

// 全部 5 类人类可读用户日志级别前缀（与机器协议行解耦，保持 is_protocol_line 语义纯净）。
inline constexpr std::string_view kPrefixDebug = "@@PETIT:DEBUG@@ ";
inline constexpr std::string_view kPrefixInfo = "@@PETIT:INFO@@ ";
inline constexpr std::string_view kPrefixOk = "@@PETIT:OK@@ ";
inline constexpr std::string_view kPrefixWarn = "@@PETIT:WARN@@ ";
inline constexpr std::string_view kPrefixErr = "@@PETIT:ERR@@ ";
inline constexpr std::string_view kRedactedSecret = "[REDACTED_SECRET]";
inline constexpr std::string_view kRedactedDepthLimit = "[REDACTED_DEPTH_LIMIT]";
inline constexpr int kMaxTelemetrySanitizeDepth = 64;

// 判断消息是否为机器协议行（仅匹配 6 类机器协议，直通输出不得经人类日志分类器改写）。
bool is_protocol_line(std::string_view line) noexcept;

// 判断消息是否已携带 5 类标准人类级别日志前缀。
bool is_level_log_line(std::string_view line) noexcept;

// 将级别字符串或 LogLevel 映射为标准 @@PETIT:<LEVEL>@@ 前缀（未知回落 kPrefixInfo）。
std::string_view level_log_prefix(std::string_view level) noexcept;
constexpr std::string_view level_log_prefix(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::Debug: return kPrefixDebug;
    case LogLevel::Info: return kPrefixInfo;
    case LogLevel::Warn: return kPrefixWarn;
    case LogLevel::Error: return kPrefixErr;
    case LogLevel::Ok: return kPrefixOk;
    }
    return kPrefixInfo;
}

// 轻量敏感键判定与递归脱敏辅助：防止星码/兑换码/Token/API Key 明文进入 CONFIG_ACK、METRIC 或 TASK_RESULT。
bool is_sensitive_telemetry_key(std::string_view key) noexcept;
JsonValue sanitize_telemetry_value(std::string_view key, const JsonValue& value);
JsonValue sanitize_telemetry_json(const JsonValue& value);
std::string sanitize_sensitive_text(std::string_view text);

// 统一机器协议发射器：负责单行净化、轻量敏感清洗与标准前缀封装，彻底消除各业务文件手拼协议头。
class ProtocolEmitter {
public:
    using SinkFn = std::function<void(std::string_view)>;

    ProtocolEmitter() = default;
    explicit ProtocolEmitter(SinkFn sink) : sink_(std::move(sink)) {}

    bool valid() const noexcept { return static_cast<bool>(sink_); }

    static bool is_sensitive_key(std::string_view key) noexcept;
    static JsonValue sanitize_json(const JsonValue& payload);
    static std::string sanitize_text(std::string_view text);
    static std::string format_prefixed(std::string_view prefix, std::string_view payload);
    static std::string format_task_result(std::string_view json_payload);
    static std::string format_task_result_json(const JsonValue& payload);
    static std::string format_metric(std::string_view json_payload);
    static std::string format_metric_json(const JsonValue& payload);
    static std::string format_shot(std::string_view payload);
    static std::string format_gallery(std::string_view payload);
    static std::string format_config_ack(std::string_view json_payload);
    static std::string format_config_ack_json(const JsonValue& payload);
    static std::string format_risk(std::string_view category, std::string_view detail = {});
    static std::string format_level_log(std::string_view level, std::string_view msg);

    void emit_raw_line(std::string_view line) const;
    void emit_task_result(std::string_view json_payload) const;
    void emit_task_result_json(const JsonValue& payload) const;
    void emit_metric(std::string_view json_payload) const;
    void emit_metric_json(const JsonValue& payload) const;
    void emit_shot(std::string_view payload) const;
    void emit_gallery(std::string_view payload) const;
    void emit_config_ack(std::string_view json_payload) const;
    void emit_config_ack_json(const JsonValue& payload) const;
    void emit_risk(std::string_view category, std::string_view detail = {}) const;
    void emit_level_log(std::string_view level, std::string_view msg) const;
    void emit_level_log(LogLevel level, std::string_view msg) const;

private:
    void emit_prefixed(std::string_view prefix, std::string_view payload) const;

    SinkFn sink_;
};

// 42 项对外任务（44 个注册动作）成熟度分级（严格对齐 docs/arch/REFACTOR_BLUEPRINT.md §5）。
enum class TaskMaturity : std::uint8_t {
    Stable = 0,
    New,
    Experimental,
};

constexpr std::string_view task_maturity_to_string(TaskMaturity maturity) noexcept {
    switch (maturity) {
    case TaskMaturity::Stable: return "stable";
    case TaskMaturity::New: return "new";
    case TaskMaturity::Experimental: return "experimental";
    }
    return "experimental";
}

TaskMaturity action_maturity(std::string_view action_name) noexcept;

// 全量 44 个注册动作通用 TASK_RESULT 载体（同时满足 Kotlin AgentTaskResultWire 与 M1 统一观测字段）。
struct TaskResultPayload {
    int schema_version = 1;
    std::string execution_id;
    std::string task_instance_id;
    int task_attempt = 0;
    std::int64_t display_generation = 0;
    std::string action;
    bool ok = false;
    std::string outcome; // "SUCCEEDED" | "CANCELLED" | "FAILED"
    ErrorCode error_code = ErrorCode::None;
    std::string error_code_override;
    std::string stage;
    std::string domain; // 可选：非空时直出 "domain"，免去重复 parse/dump 往返
    TaskMaturity maturity = TaskMaturity::Stable;
    std::string detail;
    std::int64_t elapsed_ms = 0;
    bool stop_requested = false;
    int repeat_count = 0;
    bool is_fallback = false;
};

std::string format_task_result_json(const TaskResultPayload& payload);

// S1 通用配置回执 v2 校验结果（从 coastal_micro_runner 下沉至 L0，供全量 Action 复用）。
struct GenericConfigAckV2Result {
    bool has_stamp = false;
    bool accepted = true;
    std::string semantic_hash;
    std::string reject_code;
    std::string reject_reason;
    std::string ack_line;
};

std::optional<std::string> format_pi_config_ack_line(std::string_view action_name,
                                                     std::string_view custom_action_param_json,
                                                     bool ort_allow_spinning_disabled = true);

bool emit_pi_config_ack_if_present(const ProtocolEmitter& emitter,
                                   std::string_view action_name,
                                   std::string_view custom_action_param_json,
                                   bool ort_allow_spinning_disabled = true);

GenericConfigAckV2Result evaluate_generic_config_ack_v2(std::string_view action_name,
                                                        std::string_view custom_action_param_json,
                                                        bool ort_allow_spinning_disabled = true);

bool emit_generic_config_ack_v2_if_present(const ProtocolEmitter& emitter,
                                           std::string_view action_name,
                                           std::string_view custom_action_param_json,
                                           bool ort_allow_spinning_disabled = true);

} // namespace petit::common
