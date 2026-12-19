#pragma once

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <string>
#include <string_view>

namespace petit::common {

inline bool is_ascii_space(unsigned char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f';
}

// 去除首尾 ASCII 空白字符（保留合法 UTF-8 多字节字节序列不被误拆）。
inline std::string_view trim_ascii_view(std::string_view sv) noexcept {
    while (!sv.empty() && is_ascii_space(static_cast<unsigned char>(sv.front()))) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && is_ascii_space(static_cast<unsigned char>(sv.back()))) {
        sv.remove_suffix(1);
    }
    return sv;
}

inline std::string trim_ascii(std::string_view sv) {
    return std::string(trim_ascii_view(sv));
}

inline bool is_whitespace_only(std::string_view sv) noexcept {
    return trim_ascii_view(sv).empty();
}

// 仅折叠 ASCII A-Z 到 a-z，避免依赖进程 locale 且不破坏 UTF-8 多字节字符。
inline std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char ch : sv) {
        if (ch >= 'A' && ch <= 'Z') {
            out.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else {
            out.push_back(static_cast<char>(ch));
        }
    }
    return out;
}

inline bool starts_with(std::string_view sv, std::string_view prefix) noexcept {
    return sv.size() >= prefix.size() && sv.compare(0, prefix.size(), prefix) == 0;
}

inline bool ends_with(std::string_view sv, std::string_view suffix) noexcept {
    return sv.size() >= suffix.size() &&
           sv.compare(sv.size() - suffix.size(), suffix.size(), suffix) == 0;
}

template <typename Range>
inline bool contains_any(std::string_view text, const Range& needles) noexcept {
    for (const auto& needle : needles) {
        const std::string_view nv(needle);
        if (!nv.empty() && text.find(nv) != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

inline bool contains_any(std::string_view text, std::initializer_list<std::string_view> needles) noexcept {
    for (std::string_view nv : needles) {
        if (!nv.empty() && text.find(nv) != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

// 将多行文本压成单行，防止协议行或结构化日志被内部换行截断。
inline std::string sanitize_single_line(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char ch : sv) {
        if (ch == '\r') {
            continue;
        }
        out.push_back(ch == '\n' ? ' ' : ch);
    }
    return out;
}

} // namespace petit::common
