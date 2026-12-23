#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "petit/common/vision/connected_components.hpp"
#include "petit/common/vision/mask_ops.hpp"
#include "petit/image.hpp"
#include "petit/types.hpp"
#include "petit/water_vision.hpp"

namespace petit::water_detail {

inline constexpr int kWorkW = 320;
inline constexpr int kWorkH = 180;
// 1280*720 / (320*180) = 16.0
inline constexpr double kAreaTo720 = 16.0;

inline int area_from_720(int area_720) {
    return std::max(4, static_cast<int>(std::lround(static_cast<double>(area_720) / kAreaTo720)));
}

inline int ksize_from_720(int k720) {
    const int k = std::max(1, static_cast<int>(std::lround(static_cast<double>(k720) / 4.0)));
    return (k % 2 == 0) ? (k + 1) : k;
}

inline Image downsample_work(const ImageView& frame_bgr) {
    const Image bgr = to_bgr24(frame_bgr);
    if (bgr.empty()) return {};
    if (bgr.width() == kWorkW && bgr.height() == kWorkH) {
        return bgr;
    }
    return resize(bgr.view(), kWorkW, kWorkH, InterpMode::Area);
}

inline bool component_touches_border(const ComponentStat& c, int w, int h, int margin = 2) {
    return c.x <= margin || c.y <= margin || (c.x + c.w) >= (w - margin) || (c.y + c.h) >= (h - margin);
}

template <typename Pred>
inline Image filter_components_custom(const ImageView& mask, Pred&& pred) {
    if (mask.empty() || mask.channels() != 1) return {};
    const int w = mask.width();
    const int h = mask.height();
    Image out(w, h, 1, 0);
    std::vector<std::int32_t> labels;
    const auto comps = common::find_connected_components(
        common::GrayView{mask.data(), w, h, mask.stride()},
        common::Connectivity::Eight,
        &labels);
    if (comps.empty() || labels.size() != static_cast<std::size_t>(w) * static_cast<std::size_t>(h)) {
        return out;
    }

    std::vector<std::vector<int>> comp_pts(comps.size());
    for (std::size_t i = 0; i < comps.size(); ++i) {
        comp_pts[i].reserve(static_cast<std::size_t>(comps[i].area));
    }
    for (int y = 0; y < h; ++y) {
        const int row_base = y * w;
        for (int x = 0; x < w; ++x) {
            const std::int32_t lb = labels[static_cast<std::size_t>(row_base + x)];
            if (lb > 0) {
                comp_pts[static_cast<std::size_t>(lb - 1)].push_back(row_base + x);
            }
        }
    }

    for (std::size_t i = 0; i < comps.size(); ++i) {
        const auto& c = comps[i];
        ComponentStat st{c.x, c.y, c.w, c.h, c.area};
        if (pred(st, comp_pts[i])) {
            for (int idx : comp_pts[i]) {
                out.row(idx / w)[idx % w] = 255;
            }
        }
    }
    return out;
}

inline Image or_binary(const ImageView& a, const ImageView& b) {
    if (a.empty()) return Image::from_view(b);
    if (b.empty()) return Image::from_view(a);
    const int w = std::min(a.width(), b.width());
    const int h = std::min(a.height(), b.height());
    Image out(w, h, 1, 0);
    const Rect roi{0, 0, w, h};
    (void)common::mask_or_inplace(out, a.subview(roi));
    (void)common::mask_or_inplace(out, b.subview(roi));
    return out;
}

inline void compute_mask_color_stats(const ImageView& small_bgr,
                                     const ImageView& small_hsv,
                                     const ImageView& mask,
                                     double& med_v,
                                     double& med_r_over_b,
                                     double* out_med_h = nullptr,
                                     double* out_med_s = nullptr,
                                     double* out_med_bg = nullptr) {
    std::vector<double> vs, rbs, hs, ss, bgs;
    const int w = small_bgr.width();
    const int h = small_bgr.height();
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* mr = mask.row(y);
        const std::uint8_t* br = small_bgr.row(y);
        const std::uint8_t* hr = small_hsv.row(y);
        for (int x = 0; x < w; ++x) {
            if (mr[x] == 0) continue;
            const double b = br[x * 3 + 0];
            const double g = br[x * 3 + 1];
            const double r = br[x * 3 + 2];
            vs.push_back(hr[x * 3 + 2]);
            rbs.push_back(r / std::max(b, 1.0));
            if (out_med_h) hs.push_back(hr[x * 3 + 0]);
            if (out_med_s) ss.push_back(hr[x * 3 + 1]);
            if (out_med_bg) bgs.push_back(b - g);
        }
    }
    med_v = median(std::move(vs));
    med_r_over_b = median(std::move(rbs));
    if (out_med_h) *out_med_h = median(std::move(hs));
    if (out_med_s) *out_med_s = median(std::move(ss));
    if (out_med_bg) *out_med_bg = median(std::move(bgs));
}

inline double mask_v_std(const ImageView& small_hsv, const std::vector<int>& pts, int w) {
    if (pts.empty()) return 0.0;
    double sum = 0.0;
    double sum_sq = 0.0;
    for (int idx : pts) {
        const double v = small_hsv.row(idx / w)[(idx % w) * 3 + 2];
        sum += v;
        sum_sq += v * v;
    }
    const double inv = 1.0 / static_cast<double>(pts.size());
    const double mean = sum * inv;
    return std::sqrt(std::max(0.0, sum_sq * inv - mean * mean));
}

inline Image clean_water_mask(const ImageView& raw, int open_720, int min_area_720, int close_720, int max_hole_720) {
    Image m = (open_720 > 1) ? morph_open_binary(raw, ksize_from_720(open_720)) : Image::from_view(raw);
    m = filter_components_by_area(m.view(), area_from_720(min_area_720));
    if (close_720 > 1) {
        m = morph_close_binary(m.view(), ksize_from_720(close_720));
    }
    if (max_hole_720 > 0) {
        m = fill_small_holes_binary(m.view(), area_from_720(max_hole_720));
    }
    return m;
}

inline double ring_water_ratio(const ImageView& water_mask, const ComponentStat& st, int pad = 3) {
    const int w = water_mask.width();
    const int h = water_mask.height();
    const int x0 = std::max(0, st.x - pad);
    const int y0 = std::max(0, st.y - pad);
    const int x1 = std::min(w - 1, st.x + st.w + pad - 1);
    const int y1 = std::min(h - 1, st.y + st.h + pad - 1);
    int total = 0, on = 0;
    for (int y = y0; y <= y1; ++y) {
        const std::uint8_t* r = water_mask.row(y);
        for (int x = x0; x <= x1; ++x) {
            if (x >= st.x && x < st.x + st.w && y >= st.y && y < st.y + st.h) continue;
            ++total;
            if (r[x] != 0) ++on;
        }
    }
    return (total > 0) ? (static_cast<double>(on) / total) : 0.0;
}

// ---- 跨水体分割子模块内部接口（L1 petit_perception 私有，绝不外泄至公开头文件） ----
void detect_cross_lighting_connected_tidal_flat(const ImageView& small,
                                                const ImageView& hsv,
                                                const ImageView& valid,
                                                const ImageView& obs_valid,
                                                int total_valid,
                                                int obs_total_valid,
                                                bool has_ocean_mask,
                                                bool has_pier_mask,
                                                bool allow_nav_merge,
                                                CoastalSceneSegment& out);

bool is_night_star_grass_inland_raw(const ImageView& small,
                                    const ImageView& hsv,
                                    const ImageView& pier_mask);

bool is_night_star_grass_inland(const ImageView& small,
                                const ImageView& hsv,
                                const ImageView& hud_valid,
                                const ImageView& ocean_mask,
                                const ImageView& pier_mask,
                                double raw_deep_ocean_ratio);

void detect_connected_tidal_flat(const ImageView& small,
                                 const ImageView& hsv,
                                 const ImageView& valid,
                                 double grass_r,
                                 double cool_snow_r,
                                 bool allow_nav_merge,
                                 CoastalSceneSegment& out);

void refine_nearshore_and_tidal_masks(const ImageView& frame_bgr,
                                      const CoordMapper* mapper,
                                      CoastalSceneSegment& out);

void populate_inland_surface_ratios(const ImageView& frame_bgr,
                                    const CoordMapper* mapper,
                                    CoastalSceneSegment& out);

Image dilate_box_fast(const ImageView& mask, int radius);

bool is_beach_true_green_grass_pixel(int b, int g, int r, int h, int s, int v, bool night_star_grass) noexcept;

bool is_beach_vivid_turf_grass_pixel(int b, int g, int r, int h, int s, int v) noexcept;

void expand_sunlit_seaweed_halo_in_tidal(const ImageView& small_180,
                                         const ImageView& hsv_180,
                                         const ImageView& hud_valid_180,
                                         const ImageView& deep_safe_180,
                                         const ImageView& pier_180,
                                         Image& tidal_180,
                                         int max_steps);

void fuse_beach_seg_into_coastal_scene(const ImageView& frame_bgr,
                                       const BeachSegResult& beach_res,
                                       const CoordMapper* mapper,
                                       CoastalSceneSegment& out);

bool needs_beach_seg_synergy_impl(const ImageView& frame_bgr,
                                  const CoastalSceneSegment& base_scene,
                                  bool force_beach_seg);

} // namespace petit::water_detail
