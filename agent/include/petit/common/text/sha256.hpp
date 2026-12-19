#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace petit::common {

// L0 零外部依赖 SHA-256（供跨端语义配置回执与匿名化摘要复用，避免各模块重复实现）。
std::array<std::uint8_t, 32> sha256_bytes(std::string_view data) noexcept;
std::string sha256_hex_lower(std::string_view data);

} // namespace petit::common
