#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "petit/image.hpp"
#include "petit/types.hpp"

namespace petit::common {

// 右下角游戏玩家 UID 涂黑基准规范（与 Kotlin core::media::UidMaskSpec 1:1 严格对齐）。
// 基准分辨率 1280x720 下覆盖 x=[1010, 1280), y=[675, 720)，同时完整包含上游 [1140,700,140,20] 区域。
inline constexpr int kUidMaskRefWidth = 1280;
inline constexpr int kUidMaskRefHeight = 720;
inline constexpr int kUidMaskMinX720 = 1010;
inline constexpr int kUidMaskMinY720 = 675;

// 计算任意分辨率下的右下角 UID 涂黑矩形 [x, y, w, h]（向下取整防高分屏/异形屏漏边）。
[[nodiscard]] inline Rect compute_uid_mask_rect(int width, int height) noexcept {
    if (width <= 0 || height <= 0) {
        return Rect{0, 0, 0, 0};
    }
    const int left = std::clamp(
        static_cast<int>(std::floor(static_cast<double>(width) *
                                    (static_cast<double>(kUidMaskMinX720) /
                                     static_cast<double>(kUidMaskRefWidth)))),
        0, width);
    const int top = std::clamp(
        static_cast<int>(std::floor(static_cast<double>(height) *
                                    (static_cast<double>(kUidMaskMinY720) /
                                     static_cast<double>(kUidMaskRefHeight)))),
        0, height);
    return Rect{left, top, std::max(0, width - left), std::max(0, height - top)};
}

// 原地涂黑右下角 UID 区域：BGR24 将前 3 通道置 0，BGRA32 同步将 Alpha 置 255（不透明纯黑），Gray8 置 0。
inline void mask_bottom_right_uid(Image& img) noexcept {
    if (img.empty()) {
        return;
    }
    const int ch = img.channels();
    if (ch < 1) {
        return;
    }
    const Rect r = compute_uid_mask_rect(img.width(), img.height());
    if (r.empty()) {
        return;
    }
    const int x_end = std::min(img.width(), r.x + r.w);
    const int y_end = std::min(img.height(), r.y + r.h);
    for (int y = r.y; y < y_end; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = r.x; x < x_end; ++x) {
            std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            if (ch == 1) {
                p[0] = 0;
            } else if (ch == 2) {
                p[0] = 0;
                p[1] = 255;
            } else {
                p[0] = 0;
                p[1] = 0;
                p[2] = 0;
                if (ch >= 4) {
                    p[3] = 255;
                }
            }
        }
    }
}

} // namespace petit::common
