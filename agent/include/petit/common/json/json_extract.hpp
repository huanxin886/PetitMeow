#pragma once

#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>

#include "petit/common/text/number_parse.hpp"
#include "petit/json_lite.hpp"

namespace petit::common {

// 从 JSON 对象中安全提取整型字段：兼容数字或字符串编码数字，彻底替代手写 std::stoi。
inline int json_int(const JsonValue& obj, std::string_view key, int fallback = 0) noexcept {
    const JsonValue* v = obj.find(key);
    if (!v) {
        return fallback;
    }
    if (v->is_number()) {
        const double d = v->as_double(static_cast<double>(fallback));
        return std::isfinite(d) ? v->as_int(fallback) : fallback;
    }
    if (v->is_string()) {
        if (const auto parsed = parse_int(v->as_string()); parsed.has_value()) {
            return *parsed;
        }
    }
    return fallback;
}

inline std::int64_t json_int64(const JsonValue& obj, std::string_view key, std::int64_t fallback = 0) noexcept {
    const JsonValue* v = obj.find(key);
    if (!v) {
        return fallback;
    }
    if (v->is_number()) {
        const double d = v->as_double(static_cast<double>(fallback));
        if (!std::isfinite(d) || d < -9223372036854775808.0 || d >= 9223372036854775808.0) {
            return fallback;
        }
        return v->as_int64(fallback);
    }
    if (v->is_string()) {
        if (const auto parsed = parse_int64(v->as_string()); parsed.has_value()) {
            return *parsed;
        }
    }
    return fallback;
}

// 安全提取有限浮点字段：自动拒绝 NaN / Inf，兼容字符串编码数值。
inline double json_double(const JsonValue& obj, std::string_view key, double fallback = 0.0) noexcept {
    const JsonValue* v = obj.find(key);
    if (!v) {
        return fallback;
    }
    if (v->is_number()) {
        const double d = v->as_double(fallback);
        return std::isfinite(d) ? d : fallback;
    }
    if (v->is_string()) {
        if (const auto parsed = parse_double(v->as_string()); parsed.has_value()) {
            return *parsed;
        }
    }
    return fallback;
}

// 安全提取布尔字段：支持原生 bool 及字符串 "true"/"false"/"1"/"0"。
inline bool json_bool(const JsonValue& obj, std::string_view key, bool fallback = false) noexcept {
    const JsonValue* v = obj.find(key);
    if (!v) {
        return fallback;
    }
    if (v->is_bool()) {
        return v->as_bool(fallback);
    }
    if (v->is_number()) {
        return v->as_int(fallback ? 1 : 0) != 0;
    }
    if (v->is_string()) {
        if (const auto parsed = parse_bool(v->as_string()); parsed.has_value()) {
            return *parsed;
        }
    }
    return fallback;
}

inline std::string json_string(const JsonValue& obj,
                               std::string_view key,
                               std::string_view fallback = {}) {
    const JsonValue* v = obj.find(key);
    if (!v || !v->is_string()) {
        return std::string(fallback);
    }
    return v->as_string();
}

// 按优先级依次尝试多个别名键（例如 camelCase 与 snake_case 兼容），命中首个字符串即返回。
inline std::string json_string_any(const JsonValue& obj,
                                   std::initializer_list<std::string_view> keys,
                                   std::string_view fallback = {}) {
    for (std::string_view key : keys) {
        if (const JsonValue* v = obj.find(key); v && v->is_string()) {
            return v->as_string();
        }
    }
    return std::string(fallback);
}

} // namespace petit::common
