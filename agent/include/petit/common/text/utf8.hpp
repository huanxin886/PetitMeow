#pragma once

#include <cstddef>
#include <string_view>

namespace petit::common {

// 统计 UTF-8 码点个数：仅对非续字节 (b & 0xC0) != 0x80 计数，避免把 3 字节中文误算成 3 个字符。
inline std::size_t utf8_codepoint_count(std::string_view s) noexcept {
    std::size_t count = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0u) != 0x80u) {
            ++count;
        }
    }
    return count;
}

} // namespace petit::common
