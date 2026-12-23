#include "line_route_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

#include "petit/coastal_contour.hpp"
#include "petit/common/vision/connected_components.hpp"
#include "petit/common/vision/mask_ops.hpp"
#include "petit/common/vision/morphology.hpp"
#include "petit/water_vision.hpp"
#include "water_mask_common.hpp"

namespace petit {
namespace {

using namespace line_route_detail;

double histogram_percentile_u8(const std::array<int, 256>& hist, int total, double pct) {
    if (total <= 0) {
        return 0.0;
    }
    const double clamped = std::clamp(pct, 0.0, 100.0);
    const double target = (clamped / 100.0) * static_cast<double>(total - 1);
    const int lo_idx = static_cast<int>(std::floor(target));
    const int hi_idx = static_cast<int>(std::ceil(target));
    const double frac = target - static_cast<double>(lo_idx);

    int acc = 0;
    int lo_val = 0;
    int hi_val = 0;
    bool got_lo = false;
    for (int v = 0; v < 256; ++v) {
        acc += hist[static_cast<std::size_t>(v)];
        if (!got_lo && acc > lo_idx) {
            lo_val = v;
            got_lo = true;
        }
        if (acc > hi_idx) {
            hi_val = v;
            break;
        }
    }
    return static_cast<double>(lo_val) + frac * static_cast<double>(hi_val - lo_val);
}

// 可分离 KxK 矩形灰度开运算（erode -> dilate），用于 15x15 L 通道白顶帽。
std::vector<std::uint8_t> morph_open_gray_rect(const std::vector<std::uint8_t>& src,
                                               int w,
                                               int h,
                                               int ksize) {
    if (w <= 0 || h <= 0 || src.size() < static_cast<std::size_t>(w) * static_cast<std::size_t>(h)) {
        return {};
    }
    const int radius = std::max(1, ksize / 2);
    return common::open_rect(common::GrayView{src.data(), w, h, w}, radius).data;
}

Image morph_open_ellipse_binary(const ImageView& mask, int ksize) {
    const Image k = make_ellipse_kernel(ksize, ksize);
    const Image er = erode_binary(mask, k.view());
    return dilate_binary(er.view(), k.view());
}

Image morph_close_ellipse_binary(const ImageView& mask, int ksize) {
    const Image k = make_ellipse_kernel(ksize, ksize);
    const Image dl = dilate_binary(mask, k.view());
    return erode_binary(dl.view(), k.view());
}

constexpr int kSoilCvW = 480;
constexpr int kSoilCvH = 270;

struct CorridorRibbonParams {
    int sat_max = 124;
    int tophat_ksize = 19;
    int tophat_min = 15;
    double lum_delta = 18.0;
    double lum_floor = 78.0;
    int min_area = 50;
    int min_span = 15;
    double min_halo_soil_ratio = 0.26;
};

Image build_inland_valid_land_mask(int kW,
                                   int kH,
                                   int src_w,
                                   int src_h,
                                   const ImageView& water_mask,
                                   const CoordMapper* mapper,
                                   bool exclude_north_cliff,
                                   const ImageView& protected_soil = {}) {
    Image valid_land = build_hud_valid_mask_small(kW, kH, /*bazaar_layout=*/false, mapper);
    const double fx = static_cast<double>(kW) / static_cast<double>(std::max(1, src_w));
    const double fy = static_cast<double>(kH) / static_cast<double>(std::max(1, src_h));
    const Rect safe = mapper ? mapper->safe_rect().clamped(src_w, src_h) : Rect{0, 0, src_w, src_h};
    const double s = mapper ? std::max(0.25, mapper->scale()) : std::max(0.25, static_cast<double>(src_h) / 720.0);

    const int tr_x = std::clamp(static_cast<int>(std::lround((safe.right() - 180.0 * s) * fx)), 0, kW);
    const int tr_y = std::clamp(static_cast<int>(std::lround((safe.y + 150.0 * s) * fy)), 0, kH);
    const int edge_l = std::clamp(static_cast<int>(std::lround((safe.x + 12.0 * s) * fx)), 0, kW);
    const int edge_r = std::clamp(static_cast<int>(std::lround((safe.right() - 12.0 * s) * fx)), 0, kW);

    const Point feet_src = mapper ? route_feet(*mapper)
                                  : Point{src_w / 2, static_cast<int>(std::lround(420.0 * s))};
    const int pfx = static_cast<int>(std::lround(static_cast<double>(feet_src.x) * fx));
    const int pfy = static_cast<int>(std::lround(static_cast<double>(feet_src.y) * fy));
    const int px0 = std::clamp(pfx - static_cast<int>(std::lround(32.0 * s * fx)), 0, kW - 1);
    const int px1 = std::clamp(pfx + static_cast<int>(std::lround(32.0 * s * fx)), 0, kW - 1);
    const int py0 = std::clamp(pfy - static_cast<int>(std::lround(88.0 * s * fy)), 0, kH - 1);
    const int py1 = std::clamp(pfy + static_cast<int>(std::lround(14.0 * s * fy)), 0, kH - 1);

    for (int y = 0; y < kH; ++y) {
        std::uint8_t* vrow = valid_land.row(y);
        for (int x = 0; x < kW; ++x) {
            if (x < edge_l || x >= edge_r || (x >= tr_x && y < tr_y) ||
                (x >= px0 && x <= px1 && y >= py0 && y <= py1)) {
                vrow[x] = 0;
            }
        }
    }

    if (!water_mask.empty() && water_mask.channels() == 1) {
        const Image wm_b = build_soil_protected_water_mask(water_mask, protected_soil, kW, kH);
        const Image wm_dil = dilate_binary(wm_b.view(), make_ellipse_kernel(9, 9).view());
        const bool has_prot = !protected_soil.empty() && protected_soil.channels() == 1;
        const Image prot_s = has_prot ? align_binary_mask_nearest(protected_soil, kW, kH) : Image{};
        for (int y = 0; y < kH; ++y) {
            std::uint8_t* vrow = valid_land.row(y);
            const std::uint8_t* brow = wm_b.row(y);
            const std::uint8_t* drow = wm_dil.row(y);
            const std::uint8_t* prow = has_prot ? prot_s.row(y) : nullptr;
            const std::uint8_t* r6 = (exclude_north_cliff && y + 6 < kH) ? wm_b.row(y + 6) : nullptr;
            const std::uint8_t* r12 = (exclude_north_cliff && y + 12 < kH) ? wm_b.row(y + 12) : nullptr;
            const std::uint8_t* r16 = (exclude_north_cliff && y + 16 < kH) ? wm_b.row(y + 16) : nullptr;
            for (int x = 0; x < kW; ++x) {
                const bool cliff_n = (r6 != nullptr && r6[x] != 0) ||
                                     (r12 != nullptr && r12[x] != 0) ||
                                     (r16 != nullptr && r16[x] != 0);
                // 避免紧邻树冠误水区的 9x9 膨胀啃噬已确认耕土路面，直接开放水体仍严格屏蔽。
                const bool soil_shield = (prow != nullptr && prow[x] != 0 && brow[x] == 0);
                if (brow[x] != 0 || (drow[x] != 0 && !soil_shield) || cliff_n) {
                    vrow[x] = 0;
                }
            }
        }
    }
    return valid_land;
}

Image extract_thin_ribbons_in_corridor(const std::vector<std::uint8_t>& lab_l,
                                       const std::vector<std::uint8_t>& hsv_s,
                                       const ImageView& corridor,
                                       const ImageView& valid_land,
                                       const ImageView& soil_b,
                                       int kW,
                                       int kH,
                                       const CorridorRibbonParams& p) {
    const std::size_t n_pix = static_cast<std::size_t>(kW) * static_cast<std::size_t>(kH);
    Image empty_small(kW, kH, 1, 0);

    std::array<int, 256> hist_soil_l{};
    int soil_px = 0;
    for (int y = 0; y < kH; ++y) {
        const std::uint8_t* sb = soil_b.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
        for (int x = 0; x < kW; ++x) {
            if (sb[x] != 0) {
                ++hist_soil_l[lab_l[roff + static_cast<std::size_t>(x)]];
                ++soil_px;
            }
        }
    }
    if (soil_px < 120) {
        return empty_small;
    }
    // 45 百分位作为耕土亮度基线，防止嵌入白线像素抬高基线（对齐 #578）。
    const double soil_l_ref = histogram_percentile_u8(hist_soil_l, soil_px, 45.0);
    const std::vector<std::uint8_t> l_opened = morph_open_gray_rect(lab_l, kW, kH, p.tophat_ksize);
    const double l_floor = std::max(p.lum_floor, soil_l_ref + p.lum_delta);

    Image cand(kW, kH, 1, 0);
    for (int y = 0; y < kH; ++y) {
        const std::uint8_t* crow = corridor.row(y);
        const std::uint8_t* vrow = valid_land.row(y);
        std::uint8_t* out_r = cand.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
        for (int x = 0; x < kW; ++x) {
            if (crow[x] == 0 || vrow[x] == 0) continue;
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            const int tophat = static_cast<int>(lab_l[idx]) - static_cast<int>(l_opened[idx]);
            if (tophat >= p.tophat_min &&
                static_cast<double>(lab_l[idx]) >= l_floor &&
                static_cast<int>(hsv_s[idx]) <= p.sat_max) {
                out_r[x] = 255;
            }
        }
    }

    cand = morph_open_ellipse_binary(cand.view(), 3);
    cand = morph_close_ellipse_binary(cand.view(), 3);

    Image inv_cand(kW, kH, 1, 0);
    for (int y = 0; y < kH; ++y) {
        const std::uint8_t* cr = cand.row(y);
        std::uint8_t* ir = inv_cand.row(y);
        for (int x = 0; x < kW; ++x) {
            ir[x] = (cr[x] == 0) ? 255 : 0;
        }
    }
    const std::vector<float> dist_l2 = compute_edt_l2(inv_cand.view());
    Image too_wide(kW, kH, 1, 0);
    bool has_too_wide = false;
    for (int y = 0; y < kH; ++y) {
        std::uint8_t* tw = too_wide.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(kW);
        for (int x = 0; x < kW; ++x) {
            if (cand.row(y)[x] != 0 && dist_l2[roff + static_cast<std::size_t>(x)] > 6.5f) {
                tw[x] = 255;
                has_too_wide = true;
            }
        }
    }
    if (has_too_wide) {
        const Image too_wide_dil = dilate_binary(too_wide.view(), make_ellipse_kernel(13, 13).view());
        subtract_binary_mask_inplace(cand, too_wide_dil.view());
    }

    std::vector<std::uint8_t> visited(n_pix, 0);
    std::vector<Point> comp;
    Image keep(kW, kH, 1, 0);
    const Image halo_kernel = make_ellipse_kernel(15, 15);

    for (int y = 0; y < kH; ++y) {
        for (int x = 0; x < kW; ++x) {
            const std::size_t start_idx =
                static_cast<std::size_t>(y) * static_cast<std::size_t>(kW) + static_cast<std::size_t>(x);
            if (cand.row(y)[x] == 0 || visited[start_idx] != 0) continue;
            comp.clear();
            comp.push_back({x, y});
            visited[start_idx] = 1;
            int x0 = x, x1 = x, y0 = y, y1 = y;
            for (std::size_t qi = 0; qi < comp.size(); ++qi) {
                const Point q = comp[qi];
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = q.y + dy;
                    if (ny < 0 || ny >= kH) continue;
                    const std::uint8_t* cr = cand.row(ny);
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = q.x + dx;
                        if (nx < 0 || nx >= kW) continue;
                        const std::size_t ni =
                            static_cast<std::size_t>(ny) * static_cast<std::size_t>(kW) + static_cast<std::size_t>(nx);
                        if (cr[nx] == 0 || visited[ni] != 0) continue;
                        visited[ni] = 1;
                        comp.push_back({nx, ny});
                        x0 = std::min(x0, nx);
                        x1 = std::max(x1, nx);
                        y0 = std::min(y0, ny);
                        y1 = std::max(y1, ny);
                    }
                }
            }
            const int area = static_cast<int>(comp.size());
            const int bw = x1 - x0 + 1;
            const int bh = y1 - y0 + 1;
            if (area < p.min_area || std::max(bw, bh) < p.min_span) continue;
            const double fill_ratio = static_cast<double>(area) / static_cast<double>(std::max(1, bw * bh));
            if (fill_ratio > 0.68 && std::min(bw, bh) > 14) continue;

            const int lx0 = std::max(0, x0 - 7);
            const int ly0 = std::max(0, y0 - 7);
            const int lx1 = std::min(kW - 1, x1 + 7);
            const int ly1 = std::min(kH - 1, y1 + 7);
            const int lw = lx1 - lx0 + 1;
            const int lh = ly1 - ly0 + 1;
            Image local_comp(lw, lh, 1, 0);
            for (const Point& pt : comp) {
                local_comp.row(pt.y - ly0)[pt.x - lx0] = 255;
            }
            const Image local_dil = dilate_binary(local_comp.view(), halo_kernel.view());
            int halo_total = 0;
            int halo_soil = 0;
            for (int yy = 0; yy < lh; ++yy) {
                const std::uint8_t* dr = local_dil.row(yy);
                const std::uint8_t* lr = local_comp.row(yy);
                const std::uint8_t* sbr = soil_b.row(ly0 + yy);
                for (int xx = 0; xx < lw; ++xx) {
                    if (dr[xx] != 0 && lr[xx] == 0) {
                        ++halo_total;
                        if (sbr[lx0 + xx] != 0) {
                            ++halo_soil;
                        }
                    }
                }
            }
            if (halo_total > 0 &&
                static_cast<double>(halo_soil) / static_cast<double>(halo_total) < p.min_halo_soil_ratio) {
                continue;
            }
            for (const Point& pt : comp) {
                keep.row(pt.y)[pt.x] = 255;
            }
        }
    }
    return keep;
}

} // namespace

Image extract_soil_guided_white_line(const ImageView& bgr_frame,
                                     const ImageView& soil_mask,
                                     const ImageView& water_mask,
                                     const ImageView& seed_line_mask,
                                     const CoordMapper* mapper) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3 || soil_mask.empty() || soil_mask.channels() != 1) {
        return {};
    }
    const int src_w = bgr_frame.width();
    const int src_h = bgr_frame.height();
    Image empty_out(src_w, src_h, 1, 0);

    const Image bgr24 = to_bgr24(bgr_frame);
    const Image small = (src_w == kSoilCvW && src_h == kSoilCvH)
                            ? bgr24.clone()
                            : resize(bgr24.view(), kSoilCvW, kSoilCvH, InterpMode::Area);
    if (small.empty()) {
        return empty_out;
    }

    const Image valid_land = build_inland_valid_land_mask(
        kSoilCvW, kSoilCvH, src_w, src_h, water_mask, mapper, /*exclude_north_cliff=*/false, soil_mask);
    const Image sm = align_binary_mask_nearest(soil_mask, kSoilCvW, kSoilCvH);

    Image soil_u8(kSoilCvW, kSoilCvH, 1, 0);
    int soil_valid_px = 0;
    for (int y = 0; y < kSoilCvH; ++y) {
        const std::uint8_t* sr = sm.row(y);
        const std::uint8_t* vr = valid_land.row(y);
        std::uint8_t* dr = soil_u8.row(y);
        for (int x = 0; x < kSoilCvW; ++x) {
            if (sr[x] != 0 && vr[x] != 0) {
                dr[x] = 255;
                ++soil_valid_px;
            }
        }
    }
    if (soil_valid_px < 260) {
        return empty_out;
    }

    Image road_seed = soil_u8.clone();
    if (!seed_line_mask.empty() && seed_line_mask.channels() == 1) {
        const Image lm = align_binary_mask_nearest(seed_line_mask, kSoilCvW, kSoilCvH);
        for (int y = 0; y < kSoilCvH; ++y) {
            const std::uint8_t* lr = lm.row(y);
            const std::uint8_t* vr = valid_land.row(y);
            std::uint8_t* rr = road_seed.row(y);
            for (int x = 0; x < kSoilCvW; ++x) {
                if (lr[x] != 0 && vr[x] != 0) {
                    rr[x] = 255;
                }
            }
        }
    }
    const Image soil_closed = morph_close_ellipse_binary(road_seed.view(), 23);
    Image corridor(kSoilCvW, kSoilCvH, 1, 0);
    for (int y = 0; y < kSoilCvH; ++y) {
        const std::uint8_t* sc = soil_closed.row(y);
        const std::uint8_t* vr = valid_land.row(y);
        std::uint8_t* cr = corridor.row(y);
        for (int x = 0; x < kSoilCvW; ++x) {
            if (sc[x] != 0 && vr[x] != 0) {
                cr[x] = 255;
            }
        }
    }

    const std::size_t n_pix = static_cast<std::size_t>(kSoilCvW) * static_cast<std::size_t>(kSoilCvH);
    std::vector<std::uint8_t> lab_l(n_pix, 0);
    std::vector<std::uint8_t> hsv_s(n_pix, 0);
    for (int y = 0; y < kSoilCvH; ++y) {
        const std::uint8_t* brow = small.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(kSoilCvW);
        for (int x = 0; x < kSoilCvW; ++x) {
            const std::uint8_t b = brow[x * 3 + 0];
            const std::uint8_t g = brow[x * 3 + 1];
            const std::uint8_t r = brow[x * 3 + 2];
            double lc = 0.0, ac = 0.0, bc = 0.0;
            bgr_to_lab_pixel(b, g, r, lc, ac, bc);
            std::uint8_t hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_pixel(b, g, r, hh, ss, vv);
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            lab_l[idx] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(lc * 2.55)), 0, 255));
            hsv_s[idx] = ss;
        }
    }

    CorridorRibbonParams params{};
    params.sat_max = 134;
    params.tophat_ksize = 19;
    params.tophat_min = 22;
    params.lum_delta = 24.0;
    params.lum_floor = 80.0;
    params.min_area = 42;
    params.min_span = 15;
    params.min_halo_soil_ratio = 0.30;

    const Image keep = extract_thin_ribbons_in_corridor(
        lab_l, hsv_s, corridor.view(), valid_land.view(), soil_u8.view(), kSoilCvW, kSoilCvH, params);
    if (count_nonzero(keep.view()) == 0) {
        return empty_out;
    }
    return (src_w == kSoilCvW && src_h == kSoilCvH)
               ? keep
               : resize(keep.view(), src_w, src_h, InterpMode::Nearest);
}

Image extract_soil_sandwich_white_line(const ImageView& bgr_frame,
                                       const ImageView& water_mask,
                                       const CoordMapper* mapper,
                                       const ImageView& soil_mask) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return {};
    }
    if (!soil_mask.empty() && soil_mask.channels() == 1 &&
        count_nonzero(soil_mask) >= scale_mask_px_threshold_720(soil_mask, 1200)) {
        return extract_soil_guided_white_line(bgr_frame, soil_mask, water_mask, {}, mapper);
    }

    const int src_w = bgr_frame.width();
    const int src_h = bgr_frame.height();
    Image empty_out(src_w, src_h, 1, 0);

    const Image bgr24 = to_bgr24(bgr_frame);
    const Image small = resize(bgr24.view(), kSoilCvW, kSoilCvH, InterpMode::Area);
    if (small.empty()) {
        return empty_out;
    }

    const Image valid_land = build_inland_valid_land_mask(
        kSoilCvW, kSoilCvH, src_w, src_h, water_mask, mapper, /*exclude_north_cliff=*/true);
    const int valid_count = count_nonzero(valid_land.view());
    if (valid_count < 3800) {
        return empty_out;
    }

    const std::size_t n_pix = static_cast<std::size_t>(kSoilCvW) * static_cast<std::size_t>(kSoilCvH);
    std::vector<std::uint8_t> lab_l(n_pix, 0);
    std::vector<std::uint8_t> lab_a(n_pix, 128);
    std::vector<std::uint8_t> hsv_s(n_pix, 0);
    std::array<int, 256> hist_l{};
    std::array<int, 256> hist_a{};

    for (int y = 0; y < kSoilCvH; ++y) {
        const std::uint8_t* brow = small.row(y);
        const std::uint8_t* vrow = valid_land.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(kSoilCvW);
        for (int x = 0; x < kSoilCvW; ++x) {
            const std::uint8_t b = brow[x * 3 + 0];
            const std::uint8_t g = brow[x * 3 + 1];
            const std::uint8_t r = brow[x * 3 + 2];
            double lc = 0.0, ac = 0.0, bc = 0.0;
            bgr_to_lab_pixel(b, g, r, lc, ac, bc);
            const auto lu = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(lc * 2.55)), 0, 255));
            const auto au = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(ac + 128.0)), 0, 255));
            std::uint8_t hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_pixel(b, g, r, hh, ss, vv);
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            lab_l[idx] = lu;
            lab_a[idx] = au;
            hsv_s[idx] = ss;
            if (vrow[x] != 0) {
                ++hist_l[lu];
                ++hist_a[au];
            }
        }
    }

    // 对齐 #578：改用 22 百分位（而非 42 百分位），避免大水面帧中耕土占比高而拉偏草地基线。
    const double grass_a = histogram_percentile_u8(hist_a, valid_count, 22.0);
    const double l_p88 = histogram_percentile_u8(hist_l, valid_count, 88.0);
    if (l_p88 < 20.0) {
        return empty_out;
    }
    const double soil_a_margin = (l_p88 < 145.0) ? 9.0 : 11.5;
    const double soil_a_thr = grass_a + soil_a_margin;

    Image soil_raw(kSoilCvW, kSoilCvH, 1, 0);
    for (int y = 0; y < kSoilCvH; ++y) {
        const std::uint8_t* vrow = valid_land.row(y);
        std::uint8_t* srow = soil_raw.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(kSoilCvW);
        for (int x = 0; x < kSoilCvW; ++x) {
            if (vrow[x] == 0) continue;
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            if (static_cast<double>(lab_a[idx]) >= soil_a_thr && static_cast<double>(lab_l[idx]) <= l_p88) {
                srow[x] = 255;
            }
        }
    }

    const Image soil_opened = morph_open_ellipse_binary(soil_raw.view(), 3);
    const Image soil_closed = morph_close_ellipse_binary(soil_opened.view(), 7);
    const Image soil_b = filter_components_by_area(soil_closed.view(), 200);
    if (count_nonzero(soil_b.view()) < 350) {
        return empty_out;
    }

    Image sandwich(kSoilCvW, kSoilCvH, 1, 0);
    static constexpr int kSteps[3] = {6, 9, 12};
    static constexpr int kDiagSteps[3] = {4, 6, 9};
    for (int y = 0; y < kSoilCvH; ++y) {
        std::uint8_t* sw_row = sandwich.row(y);
        for (int x = 0; x < kSoilCvW; ++x) {
            bool hit = false;
            for (int s_idx = 0; s_idx < 3 && !hit; ++s_idx) {
                const int d = kSteps[s_idx];
                const int dd = kDiagSteps[s_idx];
                if (x >= d && x + d < kSoilCvW &&
                    soil_b.row(y)[x - d] != 0 && soil_b.row(y)[x + d] != 0) {
                    hit = true;
                } else if (y >= d && y + d < kSoilCvH &&
                           soil_b.row(y - d)[x] != 0 && soil_b.row(y + d)[x] != 0) {
                    hit = true;
                } else if (x >= dd && x + dd < kSoilCvW && y >= dd && y + dd < kSoilCvH) {
                    if ((soil_b.row(y - dd)[x - dd] != 0 && soil_b.row(y + dd)[x + dd] != 0) ||
                        (soil_b.row(y - dd)[x + dd] != 0 && soil_b.row(y + dd)[x - dd] != 0)) {
                        hit = true;
                    }
                }
            }
            if (hit) {
                sw_row[x] = 255;
            }
        }
    }

    const Image soil_dil = dilate_binary(soil_b.view(), make_ellipse_kernel(9, 9).view());
    for (int y = 0; y < kSoilCvH; ++y) {
        if (y >= 14 && y < kSoilCvH - 14) continue;
        std::uint8_t* sw_row = sandwich.row(y);
        const std::uint8_t* sd_row = soil_dil.row(y);
        for (int x = 0; x < kSoilCvW; ++x) {
            if (sd_row[x] != 0) {
                sw_row[x] = 255;
            }
        }
    }
    const Image corridor = dilate_binary(sandwich.view(), make_ellipse_kernel(3, 3).view());

    CorridorRibbonParams params{};
    params.sat_max = 124;
    params.tophat_ksize = 19;
    params.tophat_min = 15;
    params.lum_delta = 18.0;
    params.lum_floor = 78.0;
    params.min_area = 50;
    params.min_span = 15;
    params.min_halo_soil_ratio = 0.26;

    const Image keep = extract_thin_ribbons_in_corridor(
        lab_l, hsv_s, corridor.view(), valid_land.view(), soil_b.view(), kSoilCvW, kSoilCvH, params);
    if (count_nonzero(keep.view()) == 0) {
        return empty_out;
    }
    return resize(keep.view(), src_w, src_h, InterpMode::Nearest);
}

Image gate_cv_components_by_neural_seed(const ImageView& wl_cv,
                                        const ImageView& wl_nn) {
    if (wl_cv.empty() || wl_cv.channels() != 1) {
        return {};
    }
    if (count_nonzero(wl_cv) == 0 || wl_nn.empty() || wl_nn.channels() != 1 ||
        count_nonzero(wl_nn) < scale_mask_px_threshold_720(wl_nn, 200)) {
        return Image::from_view(wl_cv);
    }

    const int src_w = wl_cv.width();
    const int src_h = wl_cv.height();
    const Image cv_s = align_binary_mask_nearest(wl_cv, kSoilCvW, kSoilCvH);
    const Image nn_s = align_binary_mask_nearest(wl_nn, kSoilCvW, kSoilCvH);
    const Image halo = dilate_binary(nn_s.view(), make_ellipse_kernel(33, 33).view());

    const std::size_t n_pix = static_cast<std::size_t>(kSoilCvW) * static_cast<std::size_t>(kSoilCvH);
    std::vector<std::uint8_t> visited(n_pix, 0);
    std::vector<Point> comp;
    Image kept(kSoilCvW, kSoilCvH, 1, 0);

    for (int y = 0; y < kSoilCvH; ++y) {
        for (int x = 0; x < kSoilCvW; ++x) {
            const std::size_t idx =
                static_cast<std::size_t>(y) * static_cast<std::size_t>(kSoilCvW) + static_cast<std::size_t>(x);
            if (cv_s.row(y)[x] == 0 || visited[idx] != 0) continue;
            comp.clear();
            comp.push_back({x, y});
            visited[idx] = 1;
            bool touches_halo = (halo.row(y)[x] != 0);
            for (std::size_t qi = 0; qi < comp.size(); ++qi) {
                const Point q = comp[qi];
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = q.y + dy;
                    if (ny < 0 || ny >= kSoilCvH) continue;
                    const std::uint8_t* cr = cv_s.row(ny);
                    const std::uint8_t* hr = halo.row(ny);
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = q.x + dx;
                        if (nx < 0 || nx >= kSoilCvW) continue;
                        const std::size_t ni =
                            static_cast<std::size_t>(ny) * static_cast<std::size_t>(kSoilCvW) + static_cast<std::size_t>(nx);
                        if (cr[nx] == 0 || visited[ni] != 0) continue;
                        visited[ni] = 1;
                        if (hr[nx] != 0) touches_halo = true;
                        comp.push_back({nx, ny});
                    }
                }
            }
            if (touches_halo) {
                for (const Point& pt : comp) {
                    kept.row(pt.y)[pt.x] = 255;
                }
            }
        }
    }
    return (src_w == kSoilCvW && src_h == kSoilCvH)
               ? kept
               : resize(kept.view(), src_w, src_h, InterpMode::Nearest);
}

Image fuse_inland_white_line_mask(const ImageView& bgr_frame,
                                  const ImageView& neural_white_line_mask,
                                  const ImageView& water_mask,
                                  const CoordMapper* mapper,
                                  bool include_soil_sandwich,
                                  const ImageView& neural_soil_mask) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return {};
    }
    const int w = bgr_frame.width();
    const int h = bgr_frame.height();
    Image wl_full(w, h, 1, 0);

    const bool has_nn_wl_plane = (!neural_white_line_mask.empty() && neural_white_line_mask.channels() == 1);
    const bool has_nn_soil_plane = (!neural_soil_mask.empty() && neural_soil_mask.channels() == 1);
    // 高耕土置信走廊免受深色树冠误水擦除，无耕土支撑的开放水域反光与白波仍 100% 擦除。
    const Image effective_wa = (!water_mask.empty() && water_mask.channels() == 1)
                                   ? build_soil_protected_water_mask(water_mask, neural_soil_mask, w, h)
                                   : Image{};
    Image aligned_nn;
    int nn_wl_px = 0;
    if (has_nn_wl_plane) {
        aligned_nn = align_binary_mask_nearest(neural_white_line_mask, w, h);
        if (!effective_wa.empty()) {
            subtract_binary_mask_inplace(aligned_nn, effective_wa.view());
        }
        nn_wl_px = count_nonzero(aligned_nn.view());
        or_binary_mask_inplace(wl_full, aligned_nn.view());
    }

    if (include_soil_sandwich) {
        const int min_nn_seed = scale_mask_px_threshold_720(wl_full.view(), 200);
        Image wl_cv;
        if (has_nn_soil_plane) {
            const int soil_px = count_nonzero(neural_soil_mask);
            // 神经白线零响应时要求更强耕土面积 (>=3500@720p) 才启动亮脊提取，按掩膜总面积归一化防跨分辨率漂移。
            const int min_soil_720 = (nn_wl_px >= min_nn_seed) ? 1200 : 3500;
            const int min_soil = scale_mask_px_threshold_720(neural_soil_mask, min_soil_720);
            if (soil_px >= min_soil) {
                wl_cv = extract_soil_guided_white_line(
                    bgr_frame, neural_soil_mask, effective_wa.view(), aligned_nn.view(), mapper);
            }
        } else if (!has_nn_wl_plane || nn_wl_px >= min_nn_seed) {
            wl_cv = extract_soil_sandwich_white_line(bgr_frame, effective_wa.view(), mapper);
        }
        if (!wl_cv.empty() && count_nonzero(wl_cv.view()) > 0) {
            if (has_nn_wl_plane && nn_wl_px >= min_nn_seed) {
                wl_cv = gate_cv_components_by_neural_seed(wl_cv.view(), aligned_nn.view());
            }
            if (!wl_cv.empty() && count_nonzero(wl_cv.view()) > 0) {
                or_binary_mask_inplace(wl_full, wl_cv.view());
            }
        }
    }
    if (!effective_wa.empty()) {
        // 擦除无耕土支撑水域内的水面亮波、反光与白色瞄准圈，保护高耕土置信路面上的白线。
        subtract_binary_mask_inplace(wl_full, effective_wa.view());
    }
    return wl_full;
}

} // namespace petit
