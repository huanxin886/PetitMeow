#include "petit/perception/onnx/ops.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace petit::perception::onnx {
namespace {

inline bool is_row_all_zero(const std::uint8_t* row, int width) noexcept {
    int x = 0;
    for (; x + 8 <= width; x += 8) {
        std::uint64_t word = 0;
        std::memcpy(&word, row + x, sizeof(word));
        if (word != 0u) {
            return false;
        }
    }
    for (; x < width; ++x) {
        if (row[x] != 0u) {
            return false;
        }
    }
    return true;
}

inline bool test_softmax_3c(float lc, float lo1, float lo2, const SoftmaxThresholdParam& p) noexcept {
    if (p.always_true) return true;
    if (p.always_false) return false;
    const float m_other = (lo1 > lo2) ? lo1 : lo2;
    if (lc < m_other - p.reject_gap) return false;
    if (lc > m_other + p.accept_gap) return true;
    return (std::exp(lo1 - lc) + std::exp(lo2 - lc)) <= p.ratio_r;
}

inline bool test_softmax_4c(float lc, float lo1, float lo2, float lo3, const SoftmaxThresholdParam& p) noexcept {
    if (p.always_true) return true;
    if (p.always_false) return false;
    const float m12 = (lo1 > lo2) ? lo1 : lo2;
    const float m_other = (m12 > lo3) ? m12 : lo3;
    if (lc < m_other - p.reject_gap) return false;
    if (lc > m_other + p.accept_gap) return true;
    return (std::exp(lo1 - lc) + std::exp(lo2 - lc) + std::exp(lo3 - lc)) <= p.ratio_r;
}

inline bool test_softmax_5c(float lc,
                            float lo1,
                            float lo2,
                            float lo3,
                            float lo4,
                            const SoftmaxThresholdParam& p) noexcept {
    if (p.always_true) return true;
    if (p.always_false) return false;
    const float m12 = (lo1 > lo2) ? lo1 : lo2;
    const float m34 = (lo3 > lo4) ? lo3 : lo4;
    const float m_other = (m12 > m34) ? m12 : m34;
    if (lc < m_other - p.reject_gap) return false;
    if (lc > m_other + p.accept_gap) return true;
    return (std::exp(lo1 - lc) + std::exp(lo2 - lc) + std::exp(lo3 - lc) + std::exp(lo4 - lc)) <= p.ratio_r;
}

} // namespace

SoftmaxThresholdParam SoftmaxThresholdParam::make(double threshold, int num_classes) noexcept {
    SoftmaxThresholdParam p{};
    if (!std::isfinite(threshold) || threshold <= 0.0) {
        p.thr = 0.0f;
        p.always_true = true;
        return p;
    }
    if (threshold >= 1.0) {
        p.thr = 1.0f;
        p.always_false = true;
        return p;
    }
    const double r = (1.0 - threshold) / threshold;
    const double km1 = static_cast<double>(std::max(1, num_classes - 1));
    constexpr float kEps = 1e-4f;
    p.thr = static_cast<float>(threshold);
    p.ratio_r = static_cast<float>(r);
    p.reject_gap = static_cast<float>(std::log(r)) + kEps;
    p.accept_gap = static_cast<float>(std::log(km1 / r)) + kEps;
    return p;
}

void softmax_threshold_3c_pair(const float* logits,
                               int grid_w,
                               int grid_h,
                               double thr1,
                               double thr2,
                               Image& out_c1,
                               Image& out_c2) {
    out_c1 = Image(grid_w, grid_h, 1, 0);
    out_c2 = Image(grid_w, grid_h, 1, 0);
    const std::size_t plane = static_cast<std::size_t>(grid_w) * static_cast<std::size_t>(grid_h);
    const float* c0 = logits;
    const float* c1 = logits + plane;
    const float* c2 = logits + 2u * plane;
    const SoftmaxThresholdParam p1 = SoftmaxThresholdParam::make(thr1, 3);
    const SoftmaxThresholdParam p2 = SoftmaxThresholdParam::make(thr2, 3);

    for (int y = 0; y < grid_h; ++y) {
        std::uint8_t* r1 = out_c1.row(y);
        std::uint8_t* r2 = out_c2.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(grid_w);
        for (int x = 0; x < grid_w; ++x) {
            const std::size_t idx = off + static_cast<std::size_t>(x);
            const float l0 = c0[idx];
            const float l1 = c1[idx];
            const float l2 = c2[idx];
            if (!std::isfinite(l0) || !std::isfinite(l1) || !std::isfinite(l2)) {
                continue;
            }
            if (test_softmax_3c(l1, l0, l2, p1)) {
                r1[x] = 255;
            }
            if (test_softmax_3c(l2, l0, l1, p2)) {
                r2[x] = 255;
            }
        }
    }
}

void softmax_threshold_inland(const float* logits,
                              int grid_w,
                              int grid_h,
                              int num_classes,
                              double wl_thr,
                              double wa_thr,
                              double soil_thr,
                              Image& out_wl,
                              Image& out_wa,
                              Image& out_soil) {
    out_wl = Image(grid_w, grid_h, 1, 0);
    out_wa = Image(grid_w, grid_h, 1, 0);
    const bool has_soil = (num_classes >= 4);
    out_soil = has_soil ? Image(grid_w, grid_h, 1, 0) : Image{};

    const std::size_t plane = static_cast<std::size_t>(grid_w) * static_cast<std::size_t>(grid_h);
    const float* c0 = logits;
    const float* c1 = logits + plane;
    const float* c2 = logits + 2u * plane;
    const float* c3 = has_soil ? (logits + 3u * plane) : nullptr;

    const SoftmaxThresholdParam p_wl = SoftmaxThresholdParam::make(wl_thr, has_soil ? 4 : 3);
    const SoftmaxThresholdParam p_wa = SoftmaxThresholdParam::make(wa_thr, has_soil ? 4 : 3);
    const SoftmaxThresholdParam p_so = SoftmaxThresholdParam::make(soil_thr, 4);

    if (has_soil) {
        for (int y = 0; y < grid_h; ++y) {
            std::uint8_t* wl_row = out_wl.row(y);
            std::uint8_t* wa_row = out_wa.row(y);
            std::uint8_t* so_row = out_soil.row(y);
            const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(grid_w);
            for (int x = 0; x < grid_w; ++x) {
                const std::size_t idx = off + static_cast<std::size_t>(x);
                const float l0 = c0[idx];
                const float l1 = c1[idx];
                const float l2 = c2[idx];
                const float l3 = c3[idx];
                if (!std::isfinite(l0) || !std::isfinite(l1) || !std::isfinite(l2) || !std::isfinite(l3)) {
                    continue;
                }
                if (test_softmax_4c(l1, l0, l2, l3, p_wl)) wl_row[x] = 255;
                if (test_softmax_4c(l2, l0, l1, l3, p_wa)) wa_row[x] = 255;
                if (test_softmax_4c(l3, l0, l1, l2, p_so)) so_row[x] = 255;
            }
        }
    } else {
        for (int y = 0; y < grid_h; ++y) {
            std::uint8_t* wl_row = out_wl.row(y);
            std::uint8_t* wa_row = out_wa.row(y);
            const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(grid_w);
            for (int x = 0; x < grid_w; ++x) {
                const std::size_t idx = off + static_cast<std::size_t>(x);
                const float l0 = c0[idx];
                const float l1 = c1[idx];
                const float l2 = c2[idx];
                if (!std::isfinite(l0) || !std::isfinite(l1) || !std::isfinite(l2)) {
                    continue;
                }
                if (test_softmax_3c(l1, l0, l2, p_wl)) wl_row[x] = 255;
                if (test_softmax_3c(l2, l0, l1, p_wa)) wa_row[x] = 255;
            }
        }
    }
}

void softmax_threshold_chop_grid(const float* logits,
                                 int grid_w,
                                 int grid_h,
                                 double seed_thr,
                                 double grow_thr,
                                 double soil_thr,
                                 Image& out_tile_state,
                                 Image& out_soil_grid) {
    out_tile_state = Image(grid_w, grid_h, 1, 0);
    out_soil_grid = Image(grid_w, grid_h, 1, 0);
    const std::size_t plane = static_cast<std::size_t>(grid_w) * static_cast<std::size_t>(grid_h);
    const float* c0 = logits;
    const float* c1 = logits + plane;
    const float* c2 = logits + 2u * plane;

    const double eff_grow = std::min(seed_thr, grow_thr);
    const bool has_hysteresis = (eff_grow < seed_thr);
    const SoftmaxThresholdParam p_seed = SoftmaxThresholdParam::make(seed_thr, 3);
    const SoftmaxThresholdParam p_grow = SoftmaxThresholdParam::make(eff_grow, 3);
    const SoftmaxThresholdParam p_soil = SoftmaxThresholdParam::make(soil_thr, 3);

    for (int y = 0; y < grid_h; ++y) {
        std::uint8_t* st_row = out_tile_state.row(y);
        std::uint8_t* so_row = out_soil_grid.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(grid_w);
        for (int x = 0; x < grid_w; ++x) {
            const std::size_t idx = off + static_cast<std::size_t>(x);
            const float l0 = c0[idx];
            const float l1 = c1[idx];
            const float l2 = c2[idx];
            if (!std::isfinite(l0) || !std::isfinite(l1) || !std::isfinite(l2)) {
                continue;
            }
            if (test_softmax_3c(l1, l0, l2, p_seed)) {
                st_row[x] = 2u;
            } else if (has_hysteresis && test_softmax_3c(l1, l0, l2, p_grow)) {
                st_row[x] = 1u;
            }
            if (test_softmax_3c(l2, l0, l1, p_soil)) {
                so_row[x] = 255u;
            }
        }
    }
}

void softmax_threshold_viewgen_5c(const float* logits,
                                  int grid_w,
                                  int grid_h,
                                  double white_line_thr,
                                  double water_thr,
                                  double soil_thr,
                                  double tile_thr,
                                  Image& out_wl,
                                  Image& out_water,
                                  Image& out_soil,
                                  Image& out_tile) {
    out_wl = Image(grid_w, grid_h, 1, 0);
    out_water = Image(grid_w, grid_h, 1, 0);
    out_soil = Image(grid_w, grid_h, 1, 0);
    out_tile = Image(grid_w, grid_h, 1, 0);

    const std::size_t plane = static_cast<std::size_t>(grid_w) * static_cast<std::size_t>(grid_h);
    const float* c0 = logits;
    const float* c1 = logits + plane;
    const float* c2 = logits + 2u * plane;
    const float* c3 = logits + 3u * plane;
    const float* c4 = logits + 4u * plane;

    const SoftmaxThresholdParam p1 = SoftmaxThresholdParam::make(white_line_thr, 5);
    const SoftmaxThresholdParam p2 = SoftmaxThresholdParam::make(water_thr, 5);
    const SoftmaxThresholdParam p3 = SoftmaxThresholdParam::make(soil_thr, 5);
    const SoftmaxThresholdParam p4 = SoftmaxThresholdParam::make(tile_thr, 5);

    for (int y = 0; y < grid_h; ++y) {
        std::uint8_t* wl_row = out_wl.row(y);
        std::uint8_t* wa_row = out_water.row(y);
        std::uint8_t* so_row = out_soil.row(y);
        std::uint8_t* ti_row = out_tile.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(grid_w);
        for (int x = 0; x < grid_w; ++x) {
            const std::size_t idx = off + static_cast<std::size_t>(x);
            const float l0 = c0[idx];
            const float l1 = c1[idx];
            const float l2 = c2[idx];
            const float l3 = c3[idx];
            const float l4 = c4[idx];
            if (!std::isfinite(l0) || !std::isfinite(l1) || !std::isfinite(l2) ||
                !std::isfinite(l3) || !std::isfinite(l4)) {
                continue;
            }
            // 快速跳过纯背景占优像素（约 >90% 像素零 exp 调用），前景边界按 white_line > water > soil > chop_tile 互斥优先。
            if (l1 >= l0 && l1 >= l2 && l1 >= l3 && l1 >= l4) {
                if (test_softmax_5c(l1, l0, l2, l3, l4, p1)) {
                    wl_row[x] = 255u;
                }
            } else if (l2 >= l0 && l2 >= l1 && l2 >= l3 && l2 >= l4) {
                if (test_softmax_5c(l2, l0, l1, l3, l4, p2)) {
                    wa_row[x] = 255u;
                }
            } else if (l3 >= l0 && l3 >= l1 && l3 >= l2 && l3 >= l4) {
                if (test_softmax_5c(l3, l0, l1, l2, l4, p3)) {
                    so_row[x] = 255u;
                }
            } else if (l4 >= l0 && l4 >= l1 && l4 >= l2 && l4 >= l3) {
                if (test_softmax_5c(l4, l0, l1, l2, l3, p4)) {
                    ti_row[x] = 255u;
                }
            }
        }
    }
}

void argmax_4c_grid(const float* logits, int grid_w, int grid_h, Image& out_class_grid) {
    out_class_grid = Image(grid_w, grid_h, 1, 0);
    const std::size_t plane = static_cast<std::size_t>(grid_w) * static_cast<std::size_t>(grid_h);
    const float* c0 = logits;
    const float* c1 = logits + plane;
    const float* c2 = logits + 2u * plane;
    const float* c3 = logits + 3u * plane;

    for (int y = 0; y < grid_h; ++y) {
        std::uint8_t* dst = out_class_grid.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(grid_w);
        for (int x = 0; x < grid_w; ++x) {
            const std::size_t idx = off + static_cast<std::size_t>(x);
            const float l0 = c0[idx];
            const float l1 = c1[idx];
            const float l2 = c2[idx];
            const float l3 = c3[idx];
            if (!std::isfinite(l0) || !std::isfinite(l1) || !std::isfinite(l2) || !std::isfinite(l3)) {
                dst[x] = 0u;
                continue;
            }
            std::uint8_t best_cls = 0u;
            float best_val = l0;
            if (l1 > best_val) { best_val = l1; best_cls = 1u; }
            if (l2 > best_val) { best_val = l2; best_cls = 2u; }
            if (l3 > best_val) { best_cls = 3u; }
            dst[x] = best_cls;
        }
    }
}

Image morph_open_cross3_u8(const ImageView& mask) {
    if (mask.empty() || mask.channels() != 1) {
        return {};
    }
    const int w = mask.width();
    const int h = mask.height();

    Image eroded(w, h, 1, 0);
    bool any_eroded = false;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* r_cur = mask.row(y);
        if (is_row_all_zero(r_cur, w)) {
            continue;
        }
        const std::uint8_t* r_up = (y > 0) ? mask.row(y - 1) : r_cur;
        const std::uint8_t* r_dn = (y + 1 < h) ? mask.row(y + 1) : r_cur;
        std::uint8_t* dst = eroded.row(y);
        for (int x = 0; x < w; ++x) {
            if (r_cur[x] == 0) {
                continue;
            }
            const std::uint8_t left = (x > 0) ? r_cur[x - 1] : 255u;
            const std::uint8_t right = (x + 1 < w) ? r_cur[x + 1] : 255u;
            if (left != 0 && right != 0 && r_up[x] != 0 && r_dn[x] != 0) {
                dst[x] = 255u;
                any_eroded = true;
            }
        }
    }
    if (!any_eroded) {
        return eroded;
    }

    Image opened(w, h, 1, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* r_cur = eroded.row(y);
        const std::uint8_t* r_up = (y > 0) ? eroded.row(y - 1) : nullptr;
        const std::uint8_t* r_dn = (y + 1 < h) ? eroded.row(y + 1) : nullptr;
        if (is_row_all_zero(r_cur, w) &&
            (r_up == nullptr || is_row_all_zero(r_up, w)) &&
            (r_dn == nullptr || is_row_all_zero(r_dn, w))) {
            continue;
        }
        std::uint8_t* dst = opened.row(y);
        for (int x = 0; x < w; ++x) {
            const bool on = (r_cur[x] != 0) ||
                            (x > 0 && r_cur[x - 1] != 0) ||
                            (x + 1 < w && r_cur[x + 1] != 0) ||
                            (r_up != nullptr && r_up[x] != 0) ||
                            (r_dn != nullptr && r_dn[x] != 0);
            if (on) {
                dst[x] = 255u;
            }
        }
    }
    return opened;
}

Image upsample_nearest_u8(const ImageView& src, int out_w, int out_h, int* out_nonzero) {
    if (out_nonzero != nullptr) {
        *out_nonzero = 0;
    }
    if (src.empty() || src.channels() != 1 || out_w <= 0 || out_h <= 0) {
        return {};
    }
    const int sw = src.width();
    const int sh = src.height();
    if (sw == out_w && sh == out_h) {
        Image copy = Image::from_view(src);
        if (out_nonzero != nullptr) {
            int nz = 0;
            for (int y = 0; y < sh; ++y) {
                const std::uint8_t* row = copy.row(y);
                if (is_row_all_zero(row, sw)) continue;
                for (int x = 0; x < sw; ++x) {
                    if (row[x] != 0u) ++nz;
                }
            }
            *out_nonzero = nz;
        }
        return copy;
    }

    Image dst(out_w, out_h, 1, 0);
    const double sx = static_cast<double>(sw) / static_cast<double>(out_w);
    const double sy = static_cast<double>(sh) / static_cast<double>(out_h);
    std::vector<int> x_map(static_cast<std::size_t>(out_w));
    for (int x = 0; x < out_w; ++x) {
        x_map[static_cast<std::size_t>(x)] = std::clamp(static_cast<int>(std::floor(x * sx)), 0, sw - 1);
    }

    int total_nz = 0;
    int prev_sy = -1;
    int prev_row_nz = 0;
    bool prev_row_zero = true;
    const std::uint8_t* prev_dst = nullptr;
    for (int y = 0; y < out_h; ++y) {
        const int src_y = std::clamp(static_cast<int>(std::floor(y * sy)), 0, sh - 1);
        std::uint8_t* drow = dst.row(y);
        if (src_y == prev_sy) {
            if (!prev_row_zero && prev_dst != nullptr) {
                std::memcpy(drow, prev_dst, static_cast<std::size_t>(out_w));
                total_nz += prev_row_nz;
            }
            continue;
        }
        prev_sy = src_y;
        prev_dst = drow;
        const std::uint8_t* srow = src.row(src_y);
        if (is_row_all_zero(srow, sw)) {
            prev_row_zero = true;
            prev_row_nz = 0;
            continue;
        }
        prev_row_zero = false;
        int row_nz = 0;
        for (int x = 0; x < out_w; ++x) {
            const std::uint8_t v = srow[x_map[static_cast<std::size_t>(x)]];
            drow[x] = v;
            if (v != 0u) {
                ++row_nz;
            }
        }
        prev_row_nz = row_nz;
        total_nz += row_nz;
    }
    if (out_nonzero != nullptr) {
        *out_nonzero = total_nz;
    }
    return dst;
}

void build_nearest_repeat_weights(int src_w,
                                  int src_h,
                                  int dst_w,
                                  int dst_h,
                                  std::vector<int>& out_rx,
                                  std::vector<int>& out_ry) {
    out_rx.assign(static_cast<std::size_t>(std::max(0, src_w)), 0);
    out_ry.assign(static_cast<std::size_t>(std::max(0, src_h)), 0);
    if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) {
        return;
    }
    const double sx = static_cast<double>(src_w) / static_cast<double>(dst_w);
    const double sy = static_cast<double>(src_h) / static_cast<double>(dst_h);
    for (int x = 0; x < dst_w; ++x) {
        const int src_x = std::clamp(static_cast<int>(std::floor(x * sx)), 0, src_w - 1);
        ++out_rx[static_cast<std::size_t>(src_x)];
    }
    for (int y = 0; y < dst_h; ++y) {
        const int src_y = std::clamp(static_cast<int>(std::floor(y * sy)), 0, src_h - 1);
        ++out_ry[static_cast<std::size_t>(src_y)];
    }
}

Image hysteresis_8conn_from_state_u8(const ImageView& state_grid) {
    if (state_grid.empty() || state_grid.channels() != 1) {
        return {};
    }
    const int w = state_grid.width();
    const int h = state_grid.height();
    Image out(w, h, 1, 0);

    std::vector<std::int32_t> queue;
    queue.reserve(1024);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = state_grid.row(y);
        if (is_row_all_zero(srow, w)) {
            continue;
        }
        std::uint8_t* drow = out.row(y);
        for (int x = 0; x < w; ++x) {
            if (srow[x] == 2u) {
                drow[x] = 255u;
                queue.push_back(static_cast<std::int32_t>(y * w + x));
            }
        }
    }
    if (queue.empty()) {
        return out;
    }

    for (std::size_t head = 0; head < queue.size(); ++head) {
        const int flat = queue[head];
        const int cy = flat / w;
        const int cx = flat - cy * w;
        const int y_lo = (cy > 0) ? (cy - 1) : 0;
        const int y_hi = (cy + 1 < h) ? (cy + 1) : (h - 1);
        const int x_lo = (cx > 0) ? (cx - 1) : 0;
        const int x_hi = (cx + 1 < w) ? (cx + 1) : (w - 1);
        for (int ny = y_lo; ny <= y_hi; ++ny) {
            const std::uint8_t* srow = state_grid.row(ny);
            std::uint8_t* drow = out.row(ny);
            for (int nx = x_lo; nx <= x_hi; ++nx) {
                if (drow[nx] == 0u && srow[nx] >= 1u) {
                    drow[nx] = 255u;
                    queue.push_back(static_cast<std::int32_t>(ny * w + nx));
                }
            }
        }
    }
    return out;
}

Rect map_safe_rect_to_grid(int mask_w,
                           int mask_h,
                           int target_ref_w,
                           int target_ref_h,
                           const CoordMapper* mapper) noexcept {
    if (mask_w <= 0 || mask_h <= 0) {
        return {};
    }
    Rect safe{0, 0, mask_w, mask_h};
    if (mapper != nullptr && !mapper->safe_rect().empty() &&
        target_ref_w == mapper->frame_width() && target_ref_h == mapper->frame_height()) {
        const Rect sr = mapper->safe_rect();
        const double gx = static_cast<double>(mask_w) / static_cast<double>(std::max(1, target_ref_w));
        const double gy = static_cast<double>(mask_h) / static_cast<double>(std::max(1, target_ref_h));
        const int x0 = std::clamp(static_cast<int>(std::floor(sr.x * gx)), 0, mask_w);
        const int y0 = std::clamp(static_cast<int>(std::floor(sr.y * gy)), 0, mask_h);
        const int x1 = std::clamp(static_cast<int>(std::ceil(sr.right() * gx)), x0, mask_w);
        const int y1 = std::clamp(static_cast<int>(std::ceil(sr.bottom() * gy)), y0, mask_h);
        if (x1 > x0 && y1 > y0) {
            safe = Rect{x0, y0, x1 - x0, y1 - y0};
        }
    }
    return safe;
}

void zero_rect_u8(Image& mask, int x0, int y0, int x1, int y1) noexcept {
    if (mask.empty() || mask.channels() != 1) {
        return;
    }
    const int cx0 = std::clamp(x0, 0, mask.width());
    const int cy0 = std::clamp(y0, 0, mask.height());
    const int cx1 = std::clamp(x1, cx0, mask.width());
    const int cy1 = std::clamp(y1, cy0, mask.height());
    if (cx1 <= cx0 || cy1 <= cy0) {
        return;
    }
    const std::size_t span = static_cast<std::size_t>(cx1 - cx0);
    for (int y = cy0; y < cy1; ++y) {
        std::memset(mask.row(y) + cx0, 0, span);
    }
}

void keep_only_rect_u8(Image& mask, int x0, int y0, int x1, int y1) noexcept {
    if (mask.empty() || mask.channels() != 1) {
        return;
    }
    const int w = mask.width();
    const int h = mask.height();
    const int cx0 = std::clamp(x0, 0, w);
    const int cy0 = std::clamp(y0, 0, h);
    const int cx1 = std::clamp(x1, cx0, w);
    const int cy1 = std::clamp(y1, cy0, h);
    zero_rect_u8(mask, 0, 0, w, cy0);
    zero_rect_u8(mask, 0, cy1, w, h);
    zero_rect_u8(mask, 0, cy0, cx0, cy1);
    zero_rect_u8(mask, cx1, cy0, w, cy1);
}

void apply_hud_corners_mask_grid(Image& mask, const Rect& safe) noexcept {
    if (mask.empty() || mask.channels() != 1 || safe.empty()) {
        return;
    }
    const double sx = static_cast<double>(safe.w) / 1280.0;
    const double sy = static_cast<double>(safe.h) / 720.0;
    // 屏蔽四周 HUD（左上小地图、右上菜单、左下摇杆、右下动作键）。
    zero_rect_u8(mask, safe.x, safe.y,
                 safe.x + static_cast<int>(std::lround(230.0 * sx)),
                 safe.y + static_cast<int>(std::lround(135.0 * sy)));
    zero_rect_u8(mask, safe.right() - static_cast<int>(std::lround(260.0 * sx)), safe.y,
                 safe.right(), safe.y + static_cast<int>(std::lround(120.0 * sy)));
    zero_rect_u8(mask, safe.x, safe.bottom() - static_cast<int>(std::lround(220.0 * sy)),
                 safe.x + static_cast<int>(std::lround(260.0 * sx)), safe.bottom());
    zero_rect_u8(mask, safe.right() - static_cast<int>(std::lround(280.0 * sx)),
                 safe.bottom() - static_cast<int>(std::lround(240.0 * sy)), safe.right(), safe.bottom());
}

void apply_chop_hud_and_player_mask_grid(Image& mask,
                                         int target_ref_w,
                                         int target_ref_h,
                                         const CoordMapper* mapper) {
    if (mask.empty() || mask.channels() != 1) {
        return;
    }
    const Rect safe = map_safe_rect_to_grid(mask.width(), mask.height(), target_ref_w, target_ref_h, mapper);
    apply_hud_corners_mask_grid(mask, safe);

    const double sx = static_cast<double>(safe.w) / 1280.0;
    const double sy = static_cast<double>(safe.h) / 720.0;
    const int pcx = safe.x + safe.w / 2;
    const int pcy = safe.y + static_cast<int>(std::lround(safe.h * 0.48));
    const int half_w = std::max(1, static_cast<int>(std::lround(44.0 * sx)));
    const int top_h = std::max(1, static_cast<int>(std::lround(108.0 * sy)));
    const int bot_h = std::max(1, static_cast<int>(std::lround(48.0 * sy)));
    zero_rect_u8(mask, pcx - half_w, pcy - top_h, pcx + half_w, pcy + bot_h);
}

} // namespace petit::perception::onnx
