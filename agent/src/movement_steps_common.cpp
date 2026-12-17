#include "petit/movement_steps_common.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>

#include "petit/json_lite.hpp"

namespace petit {

namespace {

constexpr double kPi = 3.14159265358979323846;

std::string trim_lower(std::string_view sv) {
    std::size_t b = 0;
    std::size_t e = sv.size();
    while (b < e && std::isspace(static_cast<unsigned char>(sv[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1]))) --e;
    std::string out;
    out.reserve(e - b);
    for (std::size_t i = b; i < e; ++i) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(sv[i]))));
    }
    return out;
}

// 严格解析秒数（支持数字或十进制数字串，拒绝布尔/空/非有限/负值/超两位小数），返回整数毫秒。
bool parse_strict_seconds_to_ms(const JsonValue& val,
                                int min_ms,
                                int max_ms,
                                int& out_ms) noexcept {
    if (val.is_bool() || val.is_null() || val.is_array() || val.is_object()) {
        return false;
    }
    double sec = 0.0;
    if (val.is_number()) {
        sec = val.as_double();
    } else if (val.is_string()) {
        const std::string& raw = val.as_string();
        std::size_t b = 0;
        std::size_t e = raw.size();
        while (b < e && std::isspace(static_cast<unsigned char>(raw[b]))) ++b;
        while (e > b && std::isspace(static_cast<unsigned char>(raw[e - 1]))) --e;
        if (b == e) return false;

        // 严格十进制格式检查：禁止科学计数法/十六进制/前导符号/超过两位小数。
        bool seen_dot = false;
        int frac_digits = 0;
        int int_digits = 0;
        for (std::size_t i = b; i < e; ++i) {
            const char c = raw[i];
            if (c >= '0' && c <= '9') {
                if (seen_dot) {
                    ++frac_digits;
                    if (frac_digits > 2) return false;
                } else {
                    ++int_digits;
                }
            } else if (c == '.' && !seen_dot) {
                seen_dot = true;
            } else {
                return false;
            }
        }
        if (int_digits == 0 && frac_digits == 0) return false;
        const std::string num_str = raw.substr(b, e - b);
        char* endp = nullptr;
        sec = std::strtod(num_str.c_str(), &endp);
        if (endp == nullptr || *endp != '\0') return false;
    } else {
        return false;
    }

    if (!std::isfinite(sec) || sec <= 0.0) {
        return false;
    }
    // 校验数值精度不超过两位小数（10ms 步进），对齐上游 #744 规则。
    const double scaled = sec * 100.0;
    const double rounded = std::round(scaled);
    if (std::fabs(scaled - rounded) > 1e-6) {
        return false;
    }
    const long long ms_ll = static_cast<long long>(rounded) * 10LL;
    if (ms_ll < min_ms || ms_ll > max_ms) {
        return false;
    }
    out_ms = static_cast<int>(ms_ll);
    return true;
}

bool parse_strict_duration_ms(const JsonValue& val,
                              int min_ms,
                              int max_ms,
                              int& out_ms) noexcept {
    if (!val.is_number()) return false;
    const double d = val.as_double();
    if (!std::isfinite(d)) return false;
    const double r = std::round(d);
    if (std::fabs(d - r) > 1e-6) return false;
    if (r < static_cast<double>(min_ms) || r > static_cast<double>(max_ms)) return false;
    out_ms = static_cast<int>(r);
    return true;
}

bool parse_strict_angle_deg(const JsonValue& val, double& out_deg) noexcept {
    if (val.is_bool() || val.is_null() || val.is_array() || val.is_object()) {
        return false;
    }
    double deg = 0.0;
    if (val.is_number()) {
        deg = val.as_double();
    } else if (val.is_string()) {
        const std::string s = trim_lower(val.as_string());
        if (s.empty()) return false;
        char* endp = nullptr;
        deg = std::strtod(s.c_str(), &endp);
        if (endp == nullptr || *endp != '\0') return false;
    } else {
        return false;
    }
    if (!std::isfinite(deg) || deg < -360.0 || deg > 360.0) {
        return false;
    }
    out_deg = deg;
    return true;
}

std::string format_seconds_compact(int duration_ms) {
    if (duration_ms % 1000 == 0) {
        return std::to_string(duration_ms / 1000);
    }
    char buf[32]{};
    const int whole = duration_ms / 1000;
    const int centis = (duration_ms % 1000) / 10;
    if (centis % 10 == 0) {
        std::snprintf(buf, sizeof(buf), "%d.%d", whole, centis / 10);
    } else {
        std::snprintf(buf, sizeof(buf), "%d.%02d", whole, centis);
    }
    return std::string(buf);
}

} // namespace

bool parse_common_move_direction(std::string_view text, CommonMoveDirection& out) noexcept {
    const std::string key = trim_lower(text);
    if (key == "forward" || key == "w" || key == "up") {
        out = CommonMoveDirection::Forward;
        return true;
    }
    if (key == "backward" || key == "back" || key == "s" || key == "down") {
        out = CommonMoveDirection::Backward;
        return true;
    }
    if (key == "left" || key == "a") {
        out = CommonMoveDirection::Left;
        return true;
    }
    if (key == "right" || key == "d") {
        out = CommonMoveDirection::Right;
        return true;
    }
    if (key == "wait" || key == "pause") {
        out = CommonMoveDirection::Wait;
        return true;
    }
    if (key == "angle") {
        out = CommonMoveDirection::Angle;
        return true;
    }
    if (key == "off" || key == "disabled" || key == "none") {
        out = CommonMoveDirection::Off;
        return true;
    }
    return false;
}

const char* common_move_direction_to_string(CommonMoveDirection dir) noexcept {
    switch (dir) {
        case CommonMoveDirection::Forward:  return "forward";
        case CommonMoveDirection::Backward: return "backward";
        case CommonMoveDirection::Left:     return "left";
        case CommonMoveDirection::Right:    return "right";
        case CommonMoveDirection::Wait:     return "wait";
        case CommonMoveDirection::Angle:    return "angle";
        case CommonMoveDirection::Off:      return "off";
    }
    return "forward";
}

double common_movement_step_stick_angle_rad(const CommonMovementStep& step) noexcept {
    switch (step.direction) {
        case CommonMoveDirection::Forward:  return -kPi * 0.5;
        case CommonMoveDirection::Right:    return 0.0;
        case CommonMoveDirection::Backward: return kPi * 0.5;
        case CommonMoveDirection::Left:     return kPi;
        case CommonMoveDirection::Angle:    return (-90.0 + step.angle_deg) * (kPi / 180.0);
        case CommonMoveDirection::Wait:
        case CommonMoveDirection::Off:
            break;
    }
    return -kPi * 0.5;
}

Result<std::vector<CommonMovementStep>> parse_common_movement_steps(
    std::string_view json_text,
    const MovementStepLimits& limits) {
    const int min_ms = std::clamp(limits.min_duration_ms, 10, 30000);
    const int max_ms = std::clamp(limits.max_duration_ms, min_ms, 30000);
    const std::string trimmed = trim_lower(json_text);
    if (trimmed.empty()) {
        return Result<std::vector<CommonMovementStep>>::success({});
    }

    auto parsed = parse_json(json_text);
    if (!parsed.ok()) {
        return Result<std::vector<CommonMovementStep>>::failure(
            "移动步骤 JSON 解析失败：" + parsed.error);
    }

    const JsonValue* route_val = &parsed.value;
    JsonValue nested_storage;
    if (parsed.value.is_object()) {
        if (const auto* en = parsed.value.find("custom_movement")) {
            if (!en->is_bool()) {
                return Result<std::vector<CommonMovementStep>>::failure(
                    "custom_movement 必须为布尔值");
            }
            if (!en->as_bool()) {
                return Result<std::vector<CommonMovementStep>>::success({});
            }
        }
        const JsonValue* mv = parsed.value.find("movements");
        if (mv == nullptr) {
            return Result<std::vector<CommonMovementStep>>::success({});
        }
        if (mv->is_string()) {
            auto sub = parse_json(mv->as_string());
            if (!sub.ok() || !sub.value.is_array()) {
                return Result<std::vector<CommonMovementStep>>::failure(
                    "movements 字符串必须是合法 JSON 数组");
            }
            nested_storage = std::move(sub.value);
            route_val = &nested_storage;
        } else {
            route_val = mv;
        }
    }

    if (!route_val->is_array()) {
        return Result<std::vector<CommonMovementStep>>::failure("移动步骤必须为 JSON 数组");
    }

    const auto& arr = route_val->as_array();
    if (arr.size() > limits.max_steps) {
        return Result<std::vector<CommonMovementStep>>::failure(
            "移动步骤数超过上限（最多 " + std::to_string(limits.max_steps) + " 步）");
    }

    std::vector<CommonMovementStep> steps;
    steps.reserve(arr.size());
    std::int64_t total_ms = 0;

    for (std::size_t idx = 0; idx < arr.size(); ++idx) {
        const JsonValue& item = arr[idx];
        const std::string tag = "第 " + std::to_string(idx + 1) + " 步";
        CommonMovementStep step{};

        if (item.is_array()) {
            const auto& tup = item.as_array();
            if (tup.size() < 2u || tup.size() > 4u || !tup[0].is_string()) {
                return Result<std::vector<CommonMovementStep>>::failure(tag + "二元组格式无效");
            }
            if (!parse_common_move_direction(tup[0].as_string(), step.direction)) {
                return Result<std::vector<CommonMovementStep>>::failure(tag + "方向无效");
            }
            if (step.direction == CommonMoveDirection::Off) {
                continue;
            }
            if (!parse_strict_seconds_to_ms(tup[1], min_ms, max_ms, step.duration_ms)) {
                return Result<std::vector<CommonMovementStep>>::failure(tag + "时长无效");
            }
            if (step.direction == CommonMoveDirection::Angle) {
                if (tup.size() < 3u || !parse_strict_angle_deg(tup[2], step.angle_deg)) {
                    return Result<std::vector<CommonMovementStep>>::failure(tag + "角度无效");
                }
                if (tup.size() >= 4u) {
                    if (!tup[3].is_bool()) {
                        return Result<std::vector<CommonMovementStep>>::failure(tag + "sprint 必须为布尔值");
                    }
                    step.sprint = tup[3].as_bool();
                }
            } else if (tup.size() >= 3u) {
                if (!tup[2].is_bool()) {
                    return Result<std::vector<CommonMovementStep>>::failure(tag + "sprint 必须为布尔值");
                }
                step.sprint = (step.direction != CommonMoveDirection::Wait) && tup[2].as_bool();
            }
        } else if (item.is_object()) {
            const JsonValue* df = item.find("direction");
            if (df == nullptr) df = item.find("dir");
            if (df == nullptr || !df->is_string() ||
                !parse_common_move_direction(df->as_string(), step.direction)) {
                return Result<std::vector<CommonMovementStep>>::failure(tag + "方向字段缺失或无效");
            }
            if (step.direction == CommonMoveDirection::Off) {
                continue;
            }
            const JsonValue* ms_f = item.find("durationMs");
            const JsonValue* sec_f = item.find("duration_s");
            if (ms_f != nullptr) {
                if (!parse_strict_duration_ms(*ms_f, min_ms, max_ms, step.duration_ms)) {
                    return Result<std::vector<CommonMovementStep>>::failure(tag + "durationMs 无效");
                }
            } else if (sec_f != nullptr) {
                if (!parse_strict_seconds_to_ms(*sec_f, min_ms, max_ms, step.duration_ms)) {
                    return Result<std::vector<CommonMovementStep>>::failure(tag + "duration_s 无效");
                }
            } else {
                return Result<std::vector<CommonMovementStep>>::failure(tag + "缺少时长字段");
            }
            if (step.direction == CommonMoveDirection::Angle) {
                const JsonValue* af = item.find("angle_deg");
                if (af == nullptr || !parse_strict_angle_deg(*af, step.angle_deg)) {
                    return Result<std::vector<CommonMovementStep>>::failure(tag + "角度字段无效");
                }
            }
            if (const JsonValue* sf = item.find("sprint")) {
                if (!sf->is_bool()) {
                    return Result<std::vector<CommonMovementStep>>::failure(tag + "sprint 必须为布尔值");
                }
                step.sprint = (step.direction != CommonMoveDirection::Wait) && sf->as_bool();
            }
        } else {
            return Result<std::vector<CommonMovementStep>>::failure(tag + "必须是数组或对象");
        }

        total_ms += step.duration_ms;
        if (total_ms > limits.max_total_ms) {
            return Result<std::vector<CommonMovementStep>>::failure("移动步骤总时长超过上限");
        }
        steps.push_back(step);
    }

    return Result<std::vector<CommonMovementStep>>::success(std::move(steps));
}

std::string serialize_common_movement_steps_tuple_json(
    const std::vector<CommonMovementStep>& steps) {
    JsonValue arr = JsonValue::array();
    for (const auto& step : steps) {
        if (step.direction == CommonMoveDirection::Off) {
            continue;
        }
        JsonValue tup = JsonValue::array();
        tup.push_back(JsonValue(common_move_direction_to_string(step.direction)));
        tup.push_back(JsonValue(format_seconds_compact(step.duration_ms)));
        if (step.direction == CommonMoveDirection::Angle) {
            tup.push_back(JsonValue(step.angle_deg));
            if (step.sprint) {
                tup.push_back(JsonValue(true));
            }
        } else if (step.sprint && step.direction != CommonMoveDirection::Wait) {
            tup.push_back(JsonValue(true));
        }
        arr.push_back(std::move(tup));
    }
    return arr.dump();
}

MovementStepsSummary summarize_common_movement_steps(
    const std::vector<CommonMovementStep>& steps) noexcept {
    MovementStepsSummary summary{};
    for (const auto& step : steps) {
        if (step.direction == CommonMoveDirection::Off) continue;
        ++summary.step_count;
        summary.total_duration_ms += step.duration_ms;
    }
    return summary;
}

} // namespace petit
