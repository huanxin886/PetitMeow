#pragma once

#include <algorithm>
#include <cstddef>
#include <vector>

namespace petit::common {

// 原地计算定长缓冲区/栈数组小样本中位数（零堆分配，O(N) 均摊；偶数长度取上下中位均值，空输入返回 0.0）。
inline double median_small(double* data, std::size_t n) noexcept {
    if (data == nullptr || n == 0u) {
        return 0.0;
    }
    const std::size_t mid = n / 2u;
    std::nth_element(data, data + static_cast<std::ptrdiff_t>(mid), data + static_cast<std::ptrdiff_t>(n));
    const double hi = data[mid];
    if ((n & 1u) != 0u) {
        return hi;
    }
    const double lo = *std::max_element(data, data + static_cast<std::ptrdiff_t>(mid));
    return 0.5 * (lo + hi);
}

// 原地计算小样本中位数（O(N) 均摊；偶数长度取上下中位均值，空输入返回 0.0）。
inline double median_small(std::vector<double>& vals) noexcept {
    return median_small(vals.data(), vals.size());
}

inline double median_small(std::vector<double>&& vals) noexcept {
    return median_small(vals);
}

} // namespace petit::common
