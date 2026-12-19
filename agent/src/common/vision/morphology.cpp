#include "petit/common/vision/morphology.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <vector>

namespace petit::common {

namespace {

// 1D 滑动窗口极值（单调双端队列），每个元素至多入队出队一次，复杂度严格 O(N)。
template <bool IsMax>
void sliding_extrema_1d(const std::uint8_t* src,
                        std::uint8_t* dst,
                        int n,
                        int radius,
                        std::vector<int>& dq) {
    if (n <= 0) {
        return;
    }
    if (radius <= 0) {
        std::memcpy(dst, src, static_cast<std::size_t>(n));
        return;
    }
    dq.resize(static_cast<std::size_t>(n));
    int head = 0;
    int tail = 0;
    for (int j = 0; j < n + radius; ++j) {
        if (j < n) {
            const std::uint8_t val = src[j];
            while (tail > head) {
                const std::uint8_t back_val = src[dq[static_cast<std::size_t>(tail - 1)]];
                if constexpr (IsMax) {
                    if (back_val <= val) {
                        --tail;
                    } else {
                        break;
                    }
                } else {
                    if (back_val >= val) {
                        --tail;
                    } else {
                        break;
                    }
                }
            }
            dq[static_cast<std::size_t>(tail++)] = j;
        }
        const int i = j - radius;
        if (i >= 0) {
            while (head < tail && dq[static_cast<std::size_t>(head)] < i - radius) {
                ++head;
            }
            dst[i] = src[dq[static_cast<std::size_t>(head)]];
        }
    }
}

template <bool IsMax>
GrayBuffer morph_rect_sep(const GrayView& src, int rx, int ry) {
    if (src.empty()) {
        return {};
    }
    const int w = src.width;
    const int h = src.height;
    const int eff_rx = std::max(0, rx);
    const int eff_ry = std::max(0, ry);

    GrayBuffer tmp(w, h, 0);
    std::vector<int> dq;
    dq.reserve(static_cast<std::size_t>(std::max(w, h)));

    for (int y = 0; y < h; ++y) {
        sliding_extrema_1d<IsMax>(src.row(y), tmp.row(y), w, eff_rx, dq);
    }
    if (eff_ry == 0) {
        return tmp;
    }

    GrayBuffer out(w, h, 0);
    std::vector<std::uint8_t> col_in(static_cast<std::size_t>(h), 0);
    std::vector<std::uint8_t> col_out(static_cast<std::size_t>(h), 0);
    for (int x = 0; x < w; ++x) {
        for (int y = 0; y < h; ++y) {
            col_in[static_cast<std::size_t>(y)] = tmp.row(y)[x];
        }
        sliding_extrema_1d<IsMax>(col_in.data(), col_out.data(), h, eff_ry, dq);
        for (int y = 0; y < h; ++y) {
            out.row(y)[x] = col_out[static_cast<std::size_t>(y)];
        }
    }
    return out;
}

} // namespace

GrayBuffer erode_rect(const GrayView& src, int rx, int ry) {
    return morph_rect_sep<false>(src, rx, ry);
}

GrayBuffer dilate_rect(const GrayView& src, int rx, int ry) {
    return morph_rect_sep<true>(src, rx, ry);
}

GrayBuffer open_rect(const GrayView& src, int rx, int ry) {
    const GrayBuffer eroded = erode_rect(src, rx, ry);
    return dilate_rect(eroded.view(), rx, ry);
}

GrayBuffer close_rect(const GrayView& src, int rx, int ry) {
    const GrayBuffer dilated = dilate_rect(src, rx, ry);
    return erode_rect(dilated.view(), rx, ry);
}

} // namespace petit::common
