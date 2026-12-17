#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "petit/types.hpp"

namespace petit {

// 公共定向移动/等待步骤类型：兼容上游 #744 (510385ee) 与 task_recovery PostHomeMovementStep。
enum class CommonMoveDirection {
    Forward,
    Backward,
    Left,
    Right,
    Wait,
    Angle,
    Off,
};

struct CommonMovementStep {
    CommonMoveDirection direction = CommonMoveDirection::Forward;
    // 整数毫秒（避免浮点累计误差，与 CUSTOM_ACTIONS.md 契约对齐）
    int duration_ms = 0;
    // 仅当 direction == Angle 时有效（度，0 = 朝前，顺时针为正）
    double angle_deg = 0.0;
    // 是否在移动段内请求疾跑（Wait 恒为 false）
    bool sprint = false;
};

struct MovementStepsSummary {
    std::size_t step_count = 0;
    std::int64_t total_duration_ms = 0;
};

struct MovementStepLimits {
    int min_duration_ms = 10;       // 0.01s，对齐上游 #744
    int max_duration_ms = 30000;    // 30.00s，对齐上游 #744；自定义序列单段可收紧至 8000ms
    std::size_t max_steps = 128;    // 防异常超长列表
    std::int64_t max_total_ms = 300000; // 单次序列总时长上限（5 分钟）
};

// 解析方向字符串（大小写不敏感，去首尾空白），支持 forward/backward/left/right/wait/angle/off 及常见简写。
bool parse_common_move_direction(std::string_view text, CommonMoveDirection& out) noexcept;

// 规范化方向枚举为标准英文字符串。
const char* common_move_direction_to_string(CommonMoveDirection dir) noexcept;

// 计算虚拟摇杆屏幕相对推杆弧度：Forward=-pi/2, Right=0, Backward=+pi/2, Left=pi, Angle=(-90+deg)*pi/180。
double common_movement_step_stick_angle_rad(const CommonMovementStep& step) noexcept;

// 解析并严格校验公共移动步骤 JSON：
// 支持：
// 1) JSON 数组（二/三/四元组 ["forward","1.25",true] 或对象 {"dir":"forward","duration_s":1.25} / {"direction":"forward","durationMs":1250}）；
// 2) 包裹对象 {"custom_movement": true/false, "movements": [...] | "[...]"}；
// 3) 空串返回空列表；direction == "off" 自动跳过（与上游 #744 / task_recovery 语义一致）。
Result<std::vector<CommonMovementStep>> parse_common_movement_steps(
    std::string_view json_text,
    const MovementStepLimits& limits = {});

// 将步骤序列化为兼容上游 #744 与 task_recovery.cpp:2784 的标准二/三/四元组 JSON 数组。
std::string serialize_common_movement_steps_tuple_json(
    const std::vector<CommonMovementStep>& steps);

// 统计有效步骤数与总时长（毫秒）。
MovementStepsSummary summarize_common_movement_steps(
    const std::vector<CommonMovementStep>& steps) noexcept;

} // namespace petit
