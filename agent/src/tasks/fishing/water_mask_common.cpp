#include "water_mask_common.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace petit {

namespace {

constexpr int kSoilWorkW = 480;
constexpr int kSoilWorkH = 270;

Image align_binary_nearest(const ImageView& src, int w, int h) {
    if (src.empty() || src.channels() != 1 || w <= 0 || h <= 0) {
        return {};
    }
    if (src.width() == w && src.height() == h) {
        return Image::from_view(src);
    }
    return resize(src, w, h, InterpMode::Nearest);
}

int scale_threshold_720(const ImageView& mask, int threshold_720) noexcept {
    if (mask.empty() || threshold_720 <= 0) {
        return std::max(1, threshold_720);
    }
    const double ratio =
        (static_cast<double>(mask.width()) * static_cast<double>(mask.height())) / (1280.0 * 720.0);
    return std::max(1, static_cast<int>(std::lround(static_cast<double>(threshold_720) * ratio)));
}

}  // namespace

Image build_soil_protected_water_mask(const ImageView& water_mask,
                                      const ImageView& neural_soil_mask,
                                      const ImageView& road_mask,
                                      int out_w,
                                      int out_h) {
    if (water_mask.empty() || water_mask.channels() != 1) {
        return {};
    }
    const int dst_w = (out_w > 0) ? out_w : water_mask.width();
    const int dst_h = (out_h > 0) ? out_h : water_mask.height();
    if (dst_w <= 0 || dst_h <= 0) {
        return {};
    }

    Image protected_water;
    if (!neural_soil_mask.empty() && neural_soil_mask.channels() == 1 &&
        count_nonzero(neural_soil_mask) >= scale_threshold_720(neural_soil_mask, 600)) {
        Image wa_s = align_binary_nearest(water_mask, kSoilWorkW, kSoilWorkH);
        const Image so_s = align_binary_nearest(neural_soil_mask, kSoilWorkW, kSoilWorkH);
        const Image k21 = make_ellipse_kernel(21, 21);
        const Image soil_closed = erode_binary(dilate_binary(so_s.view(), k21.view()).view(), k21.view());

        const int iw = kSoilWorkW + 1;
        std::vector<int> integral(static_cast<std::size_t>(kSoilWorkH + 1) * static_cast<std::size_t>(iw), 0);
        for (int y = 0; y < kSoilWorkH; ++y) {
            const std::uint8_t* srow = so_s.row(y);
            int row_sum = 0;
            const std::size_t cur_off = static_cast<std::size_t>(y + 1) * static_cast<std::size_t>(iw);
            const std::size_t prev_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(iw);
            for (int x = 0; x < kSoilWorkW; ++x) {
                row_sum += (srow[x] != 0) ? 1 : 0;
                integral[cur_off + static_cast<std::size_t>(x + 1)] =
                    integral[prev_off + static_cast<std::size_t>(x + 1)] + row_sum;
            }
        }
        auto soil_sum = [&](int x0, int y0, int x1, int y1) -> int {
            x0 = std::clamp(x0, 0, kSoilWorkW);
            x1 = std::clamp(x1, 0, kSoilWorkW);
            y0 = std::clamp(y0, 0, kSoilWorkH);
            y1 = std::clamp(y1, 0, kSoilWorkH);
            if (x1 <= x0 || y1 <= y0) return 0;
            return integral[static_cast<std::size_t>(y1) * static_cast<std::size_t>(iw) + static_cast<std::size_t>(x1)] -
                   integral[static_cast<std::size_t>(y0) * static_cast<std::size_t>(iw) + static_cast<std::size_t>(x1)] -
                   integral[static_cast<std::size_t>(y1) * static_cast<std::size_t>(iw) + static_cast<std::size_t>(x0)] +
                   integral[static_cast<std::size_t>(y0) * static_cast<std::size_t>(iw) + static_cast<std::size_t>(x0)];
        };

        static constexpr int kSandwichSteps[3] = {4, 8, 12};
        constexpr int kWinR = 7;
        for (int y = 0; y < kSoilWorkH; ++y) {
            std::uint8_t* wrow = wa_s.row(y);
            const std::uint8_t* srow = so_s.row(y);
            const std::uint8_t* crow = soil_closed.row(y);
            for (int x = 0; x < kSoilWorkW; ++x) {
                if (wrow[x] == 0) continue;
                if (srow[x] != 0) {
                    wrow[x] = 0;
                    continue;
                }
                if (crow[x] == 0) continue;
                bool flanked = false;
                for (const int d : kSandwichSteps) {
                    if ((x >= d && x + d < kSoilWorkW && srow[x - d] != 0 && srow[x + d] != 0) ||
                        (y >= d && y + d < kSoilWorkH && so_s.row(y - d)[x] != 0 && so_s.row(y + d)[x] != 0)) {
                        flanked = true;
                        break;
                    }
                    if (x >= d && x + d < kSoilWorkW && y >= d && y + d < kSoilWorkH &&
                        ((so_s.row(y - d)[x - d] != 0 && so_s.row(y + d)[x + d] != 0) ||
                         (so_s.row(y - d)[x + d] != 0 && so_s.row(y + d)[x - d] != 0))) {
                        flanked = true;
                        break;
                    }
                }
                if (flanked) {
                    wrow[x] = 0;
                    continue;
                }
                const int x0 = std::max(0, x - kWinR);
                const int y0 = std::max(0, y - kWinR);
                const int x1 = std::min(kSoilWorkW, x + kWinR + 1);
                const int y1 = std::min(kSoilWorkH, y + kWinR + 1);
                const int win_area = (x1 - x0) * (y1 - y0);
                if (win_area > 0 && soil_sum(x0, y0, x1, y1) * 100 >= win_area * 30) {
                    wrow[x] = 0;
                }
            }
        }
        protected_water = align_binary_nearest(wa_s.view(), dst_w, dst_h);
    } else {
        protected_water = align_binary_nearest(water_mask, dst_w, dst_h);
    }

    if (!protected_water.empty() && !road_mask.empty() && road_mask.channels() == 1) {
        const Image road_s = align_binary_nearest(road_mask, dst_w, dst_h);
        const Image road_pad = dilate_binary(road_s.view(), make_rect_kernel(3, 3).view());
        for (int y = 0; y < dst_h; ++y) {
            const std::uint8_t* rrow = road_pad.row(y);
            std::uint8_t* wrow = protected_water.row(y);
            for (int x = 0; x < dst_w; ++x) {
                if (rrow[x] != 0) wrow[x] = 0;
            }
        }
    }
    return protected_water;
}

}  // namespace petit
