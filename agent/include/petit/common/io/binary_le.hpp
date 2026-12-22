#pragma once

#include <cstdint>
#include <cstring>

namespace petit::common {

// L0 零外部依赖小端整数/浮点读取（无对齐要求、安全 memcpy 无 UB）。
[[nodiscard]] inline std::uint16_t read_le16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(p[0]) |
        static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8));
}

[[nodiscard]] inline std::uint32_t read_le32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

[[nodiscard]] inline std::int16_t read_le_i16(const std::uint8_t* p) noexcept {
    const std::uint16_t u = read_le16(p);
    std::int16_t v = 0;
    std::memcpy(&v, &u, sizeof(v));
    return v;
}

[[nodiscard]] inline std::int32_t read_le_i32(const std::uint8_t* p) noexcept {
    const std::uint32_t u = read_le32(p);
    std::int32_t v = 0;
    std::memcpy(&v, &u, sizeof(v));
    return v;
}

[[nodiscard]] inline float read_le_f32(const std::uint8_t* p) noexcept {
    const std::uint32_t u = read_le32(p);
    float v = 0.0f;
    std::memcpy(&v, &u, sizeof(v));
    return v;
}

} // namespace petit::common
