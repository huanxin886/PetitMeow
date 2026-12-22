#pragma once

#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "petit/common/text/ascii_str.hpp"

namespace petit::common {

// 无异常整数解析（替代 std::stoi，彻底消除畸形配置导致异常或静默 catch(...)）。
inline std::optional<int> parse_int(std::string_view raw, int base = 10) noexcept {
    const std::string_view sv = trim_ascii_view(raw);
    if (sv.empty()) {
        return std::nullopt;
    }
    const char* begin = sv.data();
    const char* end = sv.data() + sv.size();
    // std::from_chars 不接受前导 '+'，显式剥离一个 '+' 保持与常规配置习惯兼容。
    if (*begin == '+') {
        ++begin;
        if (begin == end) {
            return std::nullopt;
        }
    }
    int value = 0;
    const auto res = std::from_chars(begin, end, value, base);
    if (res.ec != std::errc{} || res.ptr != end) {
        return std::nullopt;
    }
    return value;
}

inline std::optional<std::int64_t> parse_int64(std::string_view raw, int base = 10) noexcept {
    const std::string_view sv = trim_ascii_view(raw);
    if (sv.empty()) {
        return std::nullopt;
    }
    const char* begin = sv.data();
    const char* end = sv.data() + sv.size();
    if (*begin == '+') {
        ++begin;
        if (begin == end) {
            return std::nullopt;
        }
    }
    std::int64_t value = 0;
    const auto res = std::from_chars(begin, end, value, base);
    if (res.ec != std::errc{} || res.ptr != end) {
        return std::nullopt;
    }
    return value;
}

// 无异常有限浮点数解析（拒绝 NaN / Inf 与尾随垃圾字符；栈缓冲零堆分配，严格 noexcept 安全）。
inline std::optional<double> parse_double(std::string_view raw) noexcept {
    const std::string_view sv = trim_ascii_view(raw);
    if (sv.empty() || sv.size() >= 64u) {
        return std::nullopt;
    }
    char buf[64]{};
    for (std::size_t i = 0; i < sv.size(); ++i) {
        buf[i] = sv[i];
    }
    char* end_ptr = nullptr;
    const double val = std::strtod(buf, &end_ptr);
    if (end_ptr != buf + sv.size() || !std::isfinite(val)) {
        return std::nullopt;
    }
    return val;
}

// 严格布尔字符串解析：支持 true/false/1/0/yes/no/on/off（大小写不敏感）。
inline std::optional<bool> parse_bool(std::string_view raw) noexcept {
    const std::string lower = to_lower_ascii(trim_ascii_view(raw));
    if (lower == "true" || lower == "1" || lower == "yes" || lower == "on") {
        return true;
    }
    if (lower == "false" || lower == "0" || lower == "no" || lower == "off") {
        return false;
    }
    return std::nullopt;
}

} // namespace petit::common
