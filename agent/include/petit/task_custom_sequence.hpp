#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/movement_steps_common.hpp"
#include "petit/tasks.hpp"

namespace petit {

enum class CustomStepType {
    Move,
    Wait,
    Tap,
    OcrTap,
};

enum class CustomOcrMatchMode {
    Exact,
    Contains,
};

enum class CustomOcrOnMiss {
    Stop,
    Skip,
};

struct CustomNormalizedRoi {
    double left = 0.0;
    double top = 0.0;
    double width = 1.0;
    double height = 1.0;
};

struct CustomSequenceStep {
    std::string id;
    CustomStepType type = CustomStepType::Wait;

    // MOVE / WAIT
    CommonMoveDirection direction = CommonMoveDirection::Forward;
    int duration_ms = 0;
    double angle_deg = 0.0;
    bool sprint = false;

    // TAP (相对有效内容区的归一化坐标 [0, 1])
    double u = 0.5;
    double v = 0.5;

    // OCR_TAP
    std::string text;
    CustomOcrMatchMode match_mode = CustomOcrMatchMode::Exact;
    std::optional<CustomNormalizedRoi> roi;
    int timeout_ms = 3000;
    CustomOcrOnMiss on_miss = CustomOcrOnMiss::Stop;
    double min_confidence = 0.65;
};

struct CustomSequenceConfig {
    int schema_version = 1;
    std::string name;
    std::vector<CustomSequenceStep> steps;
    // 安全边界：开启虚拟屏硬校验时拒绝 display_id <= 0（严禁注入主屏 #0）
    bool require_virtual_display = false;
    int display_id = -1; // < 0 表示未显式传入，由环境变量 PETIT_DISPLAY_ID 推导
    // 仅校验与识别预览，不发出任何触控
    bool dry_run = false;
    // 单步试运行索引（< 0 表示完整执行全部步骤）
    int single_step_index = -1;
    // OCR 轮询间隔（秒）
    double ocr_poll_interval_s = 0.20;

    static Result<CustomSequenceConfig> from_json(std::string_view json_text);
};

enum class CustomStepOutcome {
    Succeeded,
    DryRunPreview,
    SkippedTimeout,
    TimedOut,
    Ambiguous,
    InvalidConfig,
    DisplayGuardRejected,
    OutOfBounds,
    CaptureFailed,
    OcrUnavailable,
    TouchFailed,
    Stopped,
};

const char* custom_step_outcome_to_string(CustomStepOutcome outcome) noexcept;

struct CustomStepTrace {
    std::string step_id;
    CustomStepType type = CustomStepType::Wait;
    CustomStepOutcome outcome = CustomStepOutcome::Succeeded;
    int requested_ms = 0;
    int actual_ms = 0;
    int match_count = 0;
    bool clicked = false;
    Point mapped_point{};
    std::string detail;
};

struct CustomSequenceResult {
    bool ok = false;
    CustomStepOutcome final_outcome = CustomStepOutcome::Succeeded;
    int steps_executed = 0;
    int taps_sent = 0;
    int moves_executed = 0;
    int ocr_skipped = 0;
    double elapsed_s = 0.0;
    std::vector<CustomStepTrace> traces;
    std::string message;
};

// 强校验自定义序列配置（首次触控前调用，任一规则违反即返回失败）。
Result<bool> validate_custom_sequence_config(const CustomSequenceConfig& cfg);

// 将有效内容区归一化坐标 (u, v) 映射到当前帧像素坐标（不做二次 720p 缩放）。
std::optional<Point> map_normalized_content_point(double u,
                                                  double v,
                                                  const Rect& safe_rect,
                                                  int frame_w,
                                                  int frame_h) noexcept;

// 将有效内容区归一化 ROI 映射到当前帧像素矩形。
std::optional<Rect> map_normalized_content_roi(const CustomNormalizedRoi& roi,
                                               const Rect& safe_rect,
                                               int frame_w,
                                               int frame_h) noexcept;

// 执行自定义动作序列（严格校验 + 单一触控执行者 + 取消即松杆 + 严禁 Display #0）。
CustomSequenceResult run_custom_sequence(TaskContext& ctx, const CustomSequenceConfig& cfg);

} // namespace petit
