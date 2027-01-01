#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "petit/image.hpp"
#include "petit/types.hpp"

namespace petit::common {

// 游戏玩家 UID 涂黑基准规范（与 Kotlin core::media::UidMaskSpec 及 resource/data/diagnostic_images.json 1:1 严格对齐）。
// 基准分辨率 1280x720 下：
// - 右下角常驻 UID：x=[1010, 1280), y=[675, 720)（同时完整包含上游 [1140,700,140,20] 区域）；
// - 游戏内手机标题栏 UID：x=[96, 280), y=[148, 196)（上游 #1750 `phone_uid_roi: [96, 148, 184, 48]`）。
inline constexpr int kUidMaskRefWidth = 1280;
inline constexpr int kUidMaskRefHeight = 720;
inline constexpr int kUidMaskMinX720 = 1010;
inline constexpr int kUidMaskMinY720 = 675;
inline constexpr int kPhoneUidMaskX720 = 96;
inline constexpr int kPhoneUidMaskY720 = 148;
inline constexpr int kPhoneUidMaskW720 = 184;
inline constexpr int kPhoneUidMaskH720 = 48;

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

// 计算任意分辨率下游戏内手机标题栏 UID 涂黑矩形 [x, y, w, h]（水平靠左、垂直居中，整数外扩取整，与 Kotlin 1:1 一致）。
[[nodiscard]] inline Rect compute_phone_uid_mask_rect(int width, int height) noexcept {
    if (width <= 0 || height <= 0) {
        return Rect{0, 0, 0, 0};
    }
    const std::int64_t w = width;
    const std::int64_t h = height;
    const std::int64_t rw = kUidMaskRefWidth;
    const std::int64_t rh = kUidMaskRefHeight;
    const bool width_limited = (w * rh <= h * rw);
    const std::int64_t n = width_limited ? w : h;
    const std::int64_t d = width_limited ? rw : rh;
    const std::int64_t denom = 2 * d;
    auto floor_div = [](std::int64_t num, std::int64_t den) noexcept -> std::int64_t {
        std::int64_t q = num / den;
        std::int64_t r = num % den;
        if (r != 0 && ((r < 0) != (den < 0))) {
            --q;
        }
        return q;
    };
    auto ceil_div = [](std::int64_t num, std::int64_t den) noexcept -> std::int64_t {
        std::int64_t q = num / den;
        std::int64_t r = num % den;
        if (r != 0 && ((r > 0) == (den > 0))) {
            ++q;
        }
        return q;
    };
    const std::int64_t x1_num = 2 * static_cast<std::int64_t>(kPhoneUidMaskX720) * n;
    const std::int64_t x2_num = 2 * static_cast<std::int64_t>(kPhoneUidMaskX720 + kPhoneUidMaskW720) * n;
    const std::int64_t y1_num = h * d + (2 * static_cast<std::int64_t>(kPhoneUidMaskY720) - rh) * n;
    const std::int64_t y2_num = h * d + (2 * static_cast<std::int64_t>(kPhoneUidMaskY720 + kPhoneUidMaskH720) - rh) * n;
    const int left = static_cast<int>(std::clamp<std::int64_t>(floor_div(x1_num, denom), 0, w));
    const int right = static_cast<int>(std::clamp<std::int64_t>(ceil_div(x2_num, denom), left, w));
    const int top = static_cast<int>(std::clamp<std::int64_t>(floor_div(y1_num, denom), 0, h));
    const int bottom = static_cast<int>(std::clamp<std::int64_t>(ceil_div(y2_num, denom), top, h));
    return Rect{left, top, std::max(0, right - left), std::max(0, bottom - top)};
}

// 原地涂黑指定矩形：BGR24 将前 3 通道置 0，BGRA32 同步将 Alpha 置 255（不透明纯黑），Gray8 置 0。
inline void fill_uid_mask_rect(Image& img, const Rect& r) noexcept {
    if (img.empty() || r.empty()) {
        return;
    }
    const int ch = img.channels();
    if (ch < 1) {
        return;
    }
    const int x_start = std::clamp(r.x, 0, img.width());
    const int y_start = std::clamp(r.y, 0, img.height());
    const int x_end = std::clamp(r.x + r.w, x_start, img.width());
    const int y_end = std::clamp(r.y + r.h, y_start, img.height());
    for (int y = y_start; y < y_end; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = x_start; x < x_end; ++x) {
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

// 原地涂黑右下角 UID 区域（适用于确认手机面板关闭的纪念截图与地图中心缩略图）。
inline void mask_bottom_right_uid(Image& img) noexcept {
    if (img.empty() || img.channels() < 1) {
        return;
    }
    const Rect r = compute_uid_mask_rect(img.width(), img.height());
    fill_uid_mask_rect(img, r);
}

// 诊断与调试截图统一双区涂黑（fail-closed）：默认同时遮黑右下角常驻 UID 与手机标题栏 UID；
// 任一必遮区域无法计算或帧无效时返回 false，调用方应拒绝落盘/外发。
[[nodiscard]] inline bool mask_diagnostic_uid_regions(Image& img, bool phone_closed = false) noexcept {
    if (img.empty() || img.channels() < 1) {
        return false;
    }
    const Rect corner = compute_uid_mask_rect(img.width(), img.height());
    if (corner.empty()) {
        return false;
    }
    Rect phone{};
    if (!phone_closed) {
        phone = compute_phone_uid_mask_rect(img.width(), img.height());
        if (phone.empty()) {
            return false;
        }
    }
    fill_uid_mask_rect(img, corner);
    if (!phone_closed) {
        fill_uid_mask_rect(img, phone);
    }
    return true;
}

} // namespace petit::common
