#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <type_traits>
#include <vector>

namespace petit::perception {

// 一维线性重采样：将输入采样流从 src_rate_hz 线性插值到 dst_rate_hz（适配 44.1 kHz / 16 kHz -> 48 kHz）。
// 非法或空输入返回空向量；采样率相同时直接做类型转换拷贝。
template <typename OutT, typename InT>
[[nodiscard]] std::vector<OutT> linear_resample(const InT* samples,
                                                std::size_t count,
                                                int src_rate_hz,
                                                int dst_rate_hz) {
    static_assert(std::is_floating_point_v<OutT>, "linear_resample OutT must be floating-point");
    if (samples == nullptr || count == 0u || src_rate_hz <= 0 || dst_rate_hz <= 0) {
        return {};
    }
    if (src_rate_hz == dst_rate_hz) {
        std::vector<OutT> copy(count);
        for (std::size_t i = 0; i < count; ++i) {
            copy[i] = static_cast<OutT>(samples[i]);
        }
        return copy;
    }
    const double ratio = static_cast<double>(dst_rate_hz) / static_cast<double>(src_rate_hz);
    const double scaled = static_cast<double>(count) * ratio;
    if (!std::isfinite(scaled) || scaled < 0.0 ||
        scaled > static_cast<double>(std::numeric_limits<long long>::max() - 1)) {
        return {};
    }
    const long long rounded = std::llround(scaled);
    const std::size_t out_n = (rounded > 1LL) ? static_cast<std::size_t>(rounded) : 1u;
    std::vector<OutT> resampled(out_n);
    const double step = static_cast<double>(count) / static_cast<double>(out_n);
    for (std::size_t i = 0; i < out_n; ++i) {
        const double pos = static_cast<double>(i) * step;
        const std::size_t i0 = std::min(count - 1u, static_cast<std::size_t>(pos));
        const std::size_t i1 = std::min(count - 1u, i0 + 1u);
        const double frac = pos - static_cast<double>(i0);
        const double v0 = static_cast<double>(samples[i0]);
        const double v1 = static_cast<double>(samples[i1]);
        resampled[i] = static_cast<OutT>(v0 * (1.0 - frac) + v1 * frac);
    }
    return resampled;
}

} // namespace petit::perception
