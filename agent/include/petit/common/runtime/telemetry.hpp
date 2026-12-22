#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "petit/common/runtime/error.hpp"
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

// 判断消息是否为机器协议行（直通输出，不得经人类日志分类器改写）。
bool is_protocol_line(std::string_view line) noexcept;

// 统一机器协议发射器：负责单行净化与标准前缀封装，彻底消除各业务文件手拼协议头。
class ProtocolEmitter {
public:
    using SinkFn = std::function<void(std::string_view)>;

    ProtocolEmitter() = default;
    explicit ProtocolEmitter(SinkFn sink) : sink_(std::move(sink)) {}

    bool valid() const noexcept { return static_cast<bool>(sink_); }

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
