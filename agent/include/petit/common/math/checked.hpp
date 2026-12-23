#pragma once

#include <concepts>
#include <cstddef>
#include <limits>
#include <type_traits>

namespace petit::common {

// 无符号整数防溢出安全加法（排除 bool）：溢出时返回 false 且不修改 out。
// 通过 std::type_identity_t<T> 由 out 推导目标位宽，允许 (size_t, uint32_t, size_t&) 无痛调用。
template <std::unsigned_integral T>
    requires(!std::same_as<T, bool>)
[[nodiscard]] constexpr bool checked_add(std::type_identity_t<T> a,
                                         std::type_identity_t<T> b,
                                         T& out) noexcept {
    if (a > std::numeric_limits<T>::max() - b) {
        return false;
    }
    out = static_cast<T>(a + b);
    return true;
}

// 无符号整数防溢出安全乘法（排除 bool）：溢出时返回 false 且不修改 out。
template <std::unsigned_integral T>
    requires(!std::same_as<T, bool>)
[[nodiscard]] constexpr bool checked_mul(std::type_identity_t<T> a,
                                         std::type_identity_t<T> b,
                                         T& out) noexcept {
    if (a != static_cast<T>(0) && b > std::numeric_limits<T>::max() / a) {
        return false;
    }
    out = static_cast<T>(a * b);
    return true;
}

} // namespace petit::common
