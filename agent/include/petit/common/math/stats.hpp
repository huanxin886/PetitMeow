#pragma once

#include <algorithm>
#include <cstddef>
#include <vector>

namespace petit::common {

// 原地计算小样本中位数（O(N) 均摊；偶数长度取上下中位均值，空输入返回 0.0）。
inline double median_small(std::vector<double>& vals) noexcept {
    if (vals.empty()) {
        return 0.0;
    }
    const std::size_t n = vals.size();
    const std::size_t mid = n / 2u;
    std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid), vals.end());
    const double hi = vals[mid];
    if ((n & 1u) != 0u) {
        return hi;
    }
    const double lo = *std::max_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid));
    return 0.5 * (lo + hi);
}

inline double median_small(std::vector<double>&& vals) noexcept {
    return median_small(vals);
}

} // namespace petit::common
