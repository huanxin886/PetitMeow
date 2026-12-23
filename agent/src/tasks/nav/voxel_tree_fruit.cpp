// 体素地图树木/果树/建筑判别原语：树干暗核检测、绿顶亮屋脊识别、果点 DoG+Laplacian 评分、连片树冠分水岭切分与尺度估计。
#include "voxel_detector_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <queue>
#include <utility>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/voxel_detector.hpp"
#include "petit/types.hpp"

namespace petit::nav::voxel_detail {

// 检测树冠正下方是否存在居中细暗树干核心（球面展平后放松 h_ratio 上限至 0.86，保持宽实心墙拦截）。
TrunkCheckResult detect_trunk_below(const ColorField& f,
                                    const std::vector<float>& bg_l,
                                    const std::vector<std::uint8_t>& local_mask,
                                    const Rect& bbox) {
    TrunkCheckResult res{};
    const int bw = bbox.w;
    const int bh = bbox.h;
    const int y0 = std::min(f.h, bbox.y + std::max(1, bh - 2));
    const int y1 = std::min(f.h, bbox.y + bh + std::max(4, static_cast<int>(std::lround(bh * 0.65))));
    if (y1 - y0 < 2 || bw < 4) {
        return res;
    }
    const int x0 = std::max(0, bbox.x);
    const int x1 = std::min(f.w, bbox.x + bw);
    const int sw = x1 - x0;
    const int sh = y1 - y0;
    if (sw < 4 || sh < 2) {
        return res;
    }

    std::vector<float> sub_bg_vals;
    sub_bg_vals.reserve(static_cast<std::size_t>(sw * sh));
    for (int y = y0; y < y1; ++y) {
        const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(f.w);
        for (int x = x0; x < x1; ++x) {
            sub_bg_vals.push_back(bg_l[off + static_cast<std::size_t>(x)]);
        }
    }
    float ref_l = static_cast<float>(median_inplace(sub_bg_vals));

    const int pad = std::max(3, static_cast<int>(std::lround(bw * 0.28)));
    std::vector<float> side_vals;
    if (x0 - pad >= 0) {
        for (int y = y0; y < y1; ++y) {
            const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(f.w);
            for (int x = x0 - pad; x < x0; ++x) {
                side_vals.push_back(static_cast<float>(f.l_u8[off + static_cast<std::size_t>(x)]));
            }
        }
    }
    if (x1 + pad <= f.w) {
        for (int y = y0; y < y1; ++y) {
            const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(f.w);
            for (int x = x1; x < x1 + pad; ++x) {
                side_vals.push_back(static_cast<float>(f.l_u8[off + static_cast<std::size_t>(x)]));
            }
        }
    }
    if (side_vals.size() >= 6u) {
        const float p65 = static_cast<float>(percentile_inplace(side_vals, 65.0));
        ref_l = std::min(ref_l + 18.0f, std::max(ref_l, p65));
    }

    const std::size_t sn = static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh);
    std::vector<float> dl_map(sn, 0.0f);
    std::vector<std::uint8_t> not_canopy(sn, 0);
    std::vector<float> valid_dl;
    valid_dl.reserve(sn);

    for (int ry = 0; ry < sh; ++ry) {
        const int y = y0 + ry;
        const auto foff = static_cast<std::size_t>(y) * static_cast<std::size_t>(f.w);
        const auto soff = static_cast<std::size_t>(ry) * static_cast<std::size_t>(sw);
        for (int rx = 0; rx < sw; ++rx) {
            const int x = x0 + rx;
            const auto fidx = foff + static_cast<std::size_t>(x);
            const auto sidx = soff + static_cast<std::size_t>(rx);
            const bool in_c = (x >= bbox.x && x < bbox.right() && y >= bbox.y && y < bbox.bottom() &&
                               local_mask[static_cast<std::size_t>(y - bbox.y) * static_cast<std::size_t>(bw) +
                                          static_cast<std::size_t>(x - bbox.x)] != 0);
            const float bgv = bg_l[fidx];
            const float lv = static_cast<float>(f.l_u8[fidx]);
            const float dl = std::max(bgv - lv, std::min(ref_l, bgv + 18.0f) - lv);
            dl_map[sidx] = dl;
            if (!in_c) {
                not_canopy[sidx] = 1;
                valid_dl.push_back(dl);
            }
        }
    }
    if (valid_dl.size() < 4u) {
        return res;
    }

    const float peak_dl = static_cast<float>(percentile_inplace(valid_dl, 95.0));
    const float dl_thresh = std::max(std::max(20.0f, std::min(34.0f, ref_l * 0.24f)), peak_dl * 0.52f);
    std::vector<std::uint8_t> dark(sn, 0);
    for (std::size_t i = 0; i < sn; ++i) {
        if (not_canopy[i] != 0 && dl_map[i] >= dl_thresh) {
            dark[i] = 1;
        }
    }

    const LabeledCC cc = connected_components_8(dark, sw, sh);
    if (cc.stats.empty()) {
        return res;
    }

    const double mid_x = static_cast<double>(sw) * 0.5;
    const int max_ty = std::max(3, static_cast<int>(std::lround(bh * 0.25)));
    double best_score = -1.0;
    int best_cid = -1;
    double best_offset = 0.0;

    for (std::size_t i = 0; i < cc.stats.size(); ++i) {
        const auto& st = cc.stats[i];
        if (st.area < 4 || st.y > max_ty) {
            continue;
        }
        const double offset_ratio = std::abs(st.cx - mid_x) / static_cast<double>(std::max(1, bw));
        if (offset_ratio > 0.34) {
            continue;
        }
        const double score = static_cast<double>(st.area) * (1.0 - offset_ratio);
        if (score > best_score) {
            best_score = score;
            best_cid = static_cast<int>(i + 1u);
            best_offset = offset_ratio;
        }
    }
    if (best_cid < 0) {
        return res;
    }

    const auto& st = cc.stats[static_cast<std::size_t>(best_cid - 1)];
    std::vector<float> cc_dls;
    cc_dls.reserve(static_cast<std::size_t>(st.area));
    for (std::size_t i = 0; i < sn; ++i) {
        if (cc.labels[i] == best_cid) {
            cc_dls.push_back(dl_map[i]);
        }
    }
    const double dl_val = percentile_inplace(cc_dls, 75.0);
    const double w_ratio = static_cast<double>(st.w) / static_cast<double>(std::max(1, bw));
    const double h_ratio = static_cast<double>(st.h) / static_cast<double>(std::max(1, bh));
    const double fill_ratio = static_cast<double>(st.area) / static_cast<double>(std::max(1, st.w * st.h));

    res.is_wide_wall = (w_ratio >= 0.96 && h_ratio >= 0.58 && fill_ratio >= 0.72);
    res.has_trunk = (!res.is_wide_wall) &&
                    (w_ratio >= 0.16 && w_ratio <= 1.0) &&
                    (h_ratio >= 0.09 && h_ratio <= 0.86) &&
                    (best_offset <= 0.28) &&
                    (dl_val >= 22.0);
    res.dl_val = dl_val;
    res.cx_px = static_cast<double>(x0) + st.cx;
    res.cy_px = static_cast<double>(y0) + st.cy;
    return res;
}

// 检测绿顶坡屋顶中部的亮色横屋脊带（L_row - L_med >= 26 且覆盖 >= 70% 宽）。
bool has_bright_roof_ridge(const ColorField& f,
                           const std::vector<std::uint8_t>& local_mask,
                           const Rect& bbox) {
    const int bw = bbox.w;
    const int bh = bbox.h;
    if (std::min(bw, bh) < 16 ||
        static_cast<double>(std::max(bw, bh)) / static_cast<double>(std::min(bw, bh)) < 1.28) {
        return false;
    }
    std::vector<float> vals;
    vals.reserve(static_cast<std::size_t>(bw * bh));
    for (int r = 0; r < bh; ++r) {
        const auto foff = static_cast<std::size_t>(bbox.y + r) * static_cast<std::size_t>(f.w);
        const auto moff = static_cast<std::size_t>(r) * static_cast<std::size_t>(bw);
        for (int c = 0; c < bw; ++c) {
            if (local_mask[moff + static_cast<std::size_t>(c)] != 0) {
                vals.push_back(static_cast<float>(f.l_u8[foff + static_cast<std::size_t>(bbox.x + c)]));
            }
        }
    }
    if (vals.size() < 40u) {
        return false;
    }
    const double med_l = median_inplace(vals);
    const int r0 = std::max(1, bh / 6);
    const int r1 = std::min(bh - 1, bh - bh / 6);
    const int min_row_cnt = std::max(8, static_cast<int>(bw * 0.7));
    for (int r = r0; r < r1; ++r) {
        const auto foff = static_cast<std::size_t>(bbox.y + r) * static_cast<std::size_t>(f.w);
        const auto moff = static_cast<std::size_t>(r) * static_cast<std::size_t>(bw);
        int cnt = 0;
        double sum = 0.0;
        for (int c = 0; c < bw; ++c) {
            if (local_mask[moff + static_cast<std::size_t>(c)] != 0) {
                ++cnt;
                sum += static_cast<double>(f.l_u8[foff + static_cast<std::size_t>(bbox.x + c)]);
            }
        }
        if (cnt >= min_row_cnt && (sum / static_cast<double>(cnt)) - med_l >= 26.0) {
            return true;
        }
    }
    return false;
}

// 填洞后内缩树冠 ROI 掩膜归一化 DoG(a*) + 0.08 * p95(|Laplacian_3x3(L)|) + 蓝/紫/黄果兜底判据。
FruitScoreResult score_fruit_spots(const ColorField& f,
                                   const std::vector<std::uint8_t>& local_mask,
                                   const Rect& bbox,
                                   double canopy_px,
                                   const ClassicalDetectorConfig& cfg) {
    FruitScoreResult out{};
    const int x0 = std::max(0, bbox.x - 2);
    const int y0 = std::max(0, bbox.y - 2);
    const int x1 = std::min(f.w, bbox.x + bbox.w + 2);
    const int y1 = std::min(f.h, bbox.y + bbox.h + 2);
    const int cw = x1 - x0;
    const int ch = y1 - y0;
    if (cw < 5 || ch < 5) {
        return out;
    }

    const std::size_t cn = static_cast<std::size_t>(cw) * static_cast<std::size_t>(ch);
    std::vector<std::uint8_t> crop_raw(cn, 0);
    for (int r = 0; r < bbox.h; ++r) {
        const auto moff = static_cast<std::size_t>(r) * static_cast<std::size_t>(bbox.w);
        const auto coff = static_cast<std::size_t>(bbox.y - y0 + r) * static_cast<std::size_t>(cw) +
                          static_cast<std::size_t>(bbox.x - x0);
        for (int c = 0; c < bbox.w; ++c) {
            if (local_mask[moff + static_cast<std::size_t>(c)] != 0) {
                crop_raw[coff + static_cast<std::size_t>(c)] = 1;
            }
        }
    }
    const std::vector<std::uint8_t> crop_m = fill_external_holes(crop_raw, cw, ch);

    const double scale_f = std::clamp(canopy_px / 24.0, 0.5, 2.0);
    const std::vector<std::uint8_t> m_int = erode_shape_strict_u8(crop_m, cw, ch, 3, false);
    const int k_roi = std::max(5, static_cast<int>(std::lround(7.0 * scale_f)) | 1);
    std::vector<std::uint8_t> roi = erode_shape_strict_u8(crop_m, cw, ch, k_roi, true);

    auto count_nz = [](const std::vector<std::uint8_t>& v) {
        int c = 0;
        for (std::uint8_t b : v) c += (b != 0) ? 1 : 0;
        return c;
    };
    int roi_cnt = count_nz(roi);
    if (roi_cnt < 16) {
        roi = m_int;
        roi_cnt = count_nz(roi);
    }
    if (roi_cnt < 9) {
        return out;
    }

    std::vector<float> mf(cn, 0.0f);
    std::vector<float> a_mul(cn, 0.0f);
    std::vector<float> b_mul(cn, 0.0f);
    std::vector<float> l_crop(cn, 0.0f);
    for (int y = 0; y < ch; ++y) {
        const auto foff = static_cast<std::size_t>(y0 + y) * static_cast<std::size_t>(f.w);
        const auto coff = static_cast<std::size_t>(y) * static_cast<std::size_t>(cw);
        for (int x = 0; x < cw; ++x) {
            const auto fidx = foff + static_cast<std::size_t>(x0 + x);
            const auto cidx = coff + static_cast<std::size_t>(x);
            l_crop[cidx] = f.l_cie[fidx];
            if (m_int[cidx] != 0) {
                mf[cidx] = 1.0f;
                a_mul[cidx] = f.a_cie[fidx];
                b_mul[cidx] = f.b_cie[fidx];
            }
        }
    }

    const double sig_s = std::max(0.5, 0.6 * scale_f);
    const double sig_l = std::max(1.8, 2.4 * scale_f);
    const auto den_s = gaussian_blur_1d_sep(mf, cw, ch, sig_s);
    const auto den_l = gaussian_blur_1d_sep(mf, cw, ch, sig_l);
    const auto num_sa = gaussian_blur_1d_sep(a_mul, cw, ch, sig_s);
    const auto num_la = gaussian_blur_1d_sep(a_mul, cw, ch, sig_l);

    std::vector<float> da_pos_vals;
    da_pos_vals.reserve(static_cast<std::size_t>(roi_cnt));
    std::vector<float> da_diff(cn, 0.0f);
    for (std::size_t i = 0; i < cn; ++i) {
        const float sa = num_sa[i] / (den_s[i] + 1e-6f);
        const float la = num_la[i] / (den_l[i] + 1e-6f);
        da_diff[i] = sa - la;
        if (roi[i] != 0) {
            da_pos_vals.push_back(std::max(0.0f, da_diff[i]));
        }
    }
    const double da_p95 = percentile_inplace(da_pos_vals, 95.0);

    // 与 cv2.Laplacian(L, CV_32F, ksize=3) 一致：核为 [2,0,2; 0,-8,0; 2,0,2]。
    const std::vector<std::uint8_t> m_lap_er = erode_shape_strict_u8(m_int, cw, ch, 3, false);
    std::vector<std::uint8_t> m_lap(cn, 0);
    int lap_cnt = 0;
    for (std::size_t i = 0; i < cn; ++i) {
        if (m_lap_er[i] != 0 && roi[i] != 0) {
            m_lap[i] = 1;
            ++lap_cnt;
        }
    }
    if (lap_cnt < 6) {
        m_lap = roi;
    }
    std::vector<float> lap_vals;
    lap_vals.reserve(static_cast<std::size_t>(roi_cnt));
    for (int y = 0; y < ch; ++y) {
        const int ym = std::max(0, y - 1);
        const int yp = std::min(ch - 1, y + 1);
        for (int x = 0; x < cw; ++x) {
            const auto cidx = static_cast<std::size_t>(y) * static_cast<std::size_t>(cw) + static_cast<std::size_t>(x);
            if (m_lap[cidx] == 0) continue;
            const int xm = std::max(0, x - 1);
            const int xp = std::min(cw - 1, x + 1);
            const float tl = l_crop[static_cast<std::size_t>(ym) * static_cast<std::size_t>(cw) + static_cast<std::size_t>(xm)];
            const float tr = l_crop[static_cast<std::size_t>(ym) * static_cast<std::size_t>(cw) + static_cast<std::size_t>(xp)];
            const float bl = l_crop[static_cast<std::size_t>(yp) * static_cast<std::size_t>(cw) + static_cast<std::size_t>(xm)];
            const float br = l_crop[static_cast<std::size_t>(yp) * static_cast<std::size_t>(cw) + static_cast<std::size_t>(xp)];
            const float lap = 2.0f * (tl + tr + bl + br) - 8.0f * l_crop[cidx];
            lap_vals.push_back(std::abs(lap));
        }
    }
    const double combo = da_p95 + 0.08 * percentile_inplace(lap_vals, 95.0);
    out.combo = combo;
    out.da_p95 = da_p95;

    // 统计斑点连通数，既用于蓝/紫/黄果兜底判据，也填充 MapObject::dot_count。
    const auto num_sb = gaussian_blur_1d_sep(b_mul, cw, ch, sig_s);
    const auto num_lb = gaussian_blur_1d_sep(b_mul, cw, ch, sig_l);
    std::vector<std::uint8_t> spot_mask(cn, 0);
    std::vector<float> dc_roi_vals;
    dc_roi_vals.reserve(static_cast<std::size_t>(roi_cnt));
    float dc_max = 0.0f;
    for (std::size_t i = 0; i < cn; ++i) {
        if (roi[i] == 0) continue;
        const float db = (num_sb[i] / (den_s[i] + 1e-6f)) - (num_lb[i] / (den_l[i] + 1e-6f));
        const float dc = std::hypot(da_diff[i], db);
        dc_roi_vals.push_back(dc);
        dc_max = std::max(dc_max, dc);
        if (dc >= 5.0f) {
            spot_mask[i] = 1;
        }
    }
    const LabeledCC sp_cc = connected_components_8(spot_mask, cw, ch);
    const int max_spot_a = std::max(12, static_cast<int>(std::lround(0.14 * static_cast<double>(std::max(1, roi_cnt)))));
    int valid_spots = 0;
    for (const auto& st : sp_cc.stats) {
        if (st.area >= 2 && st.area <= max_spot_a) {
            ++valid_spots;
        }
    }
    const double dc_p95 = percentile_inplace(dc_roi_vals, 95.0);

    if (combo >= cfg.fruit_combo_thresh && da_p95 >= cfg.fruit_da_thresh) {
        out.is_fruit = true;
        out.dot_count = std::max(valid_spots, cfg.min_fruit_dots);
        return out;
    }
    if (valid_spots >= std::max(2, cfg.min_fruit_dots) && dc_max >= 8.0f && dc_p95 >= 3.8) {
        out.is_fruit = true;
        out.combo = std::max(combo, dc_p95);
        out.dot_count = valid_spots;
        return out;
    }
    out.dot_count = valid_spots;
    return out;
}

// 距离变换局部极大值 + 分水岭，失败时对紧贴单树宽横/竖排做长轴等距切分。
std::vector<std::vector<std::uint8_t>> try_split_cluster(const std::vector<std::uint8_t>& sub_mask,
                                                         int sw,
                                                         int sh,
                                                         double canopy_px) {
    if (sw <= 0 || sh <= 0) {
        return {};
    }
    // 四周补 1 像素 0 边框，确保贴裁剪边的树冠像素到边界距离准确。
    const int pw = sw + 2;
    const int ph = sh + 2;
    std::vector<std::uint8_t> padded(static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph), 0);
    for (int y = 0; y < sh; ++y) {
        const auto soff = static_cast<std::size_t>(y) * static_cast<std::size_t>(sw);
        const auto poff = static_cast<std::size_t>(y + 1) * static_cast<std::size_t>(pw) + 1u;
        for (int x = 0; x < sw; ++x) {
            padded[poff + static_cast<std::size_t>(x)] = sub_mask[soff + static_cast<std::size_t>(x)];
        }
    }
    const std::vector<float> pdist = distance_transform_l2(padded, pw, ph);
    const std::size_t sn = static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh);
    std::vector<float> dist(sn, 0.0f);
    float max_d = 0.0f;
    for (int y = 0; y < sh; ++y) {
        const auto soff = static_cast<std::size_t>(y) * static_cast<std::size_t>(sw);
        const auto poff = static_cast<std::size_t>(y + 1) * static_cast<std::size_t>(pw) + 1u;
        for (int x = 0; x < sw; ++x) {
            const float d = (sub_mask[soff + static_cast<std::size_t>(x)] != 0)
                                ? pdist[poff + static_cast<std::size_t>(x)]
                                : 0.0f;
            dist[soff + static_cast<std::size_t>(x)] = d;
            max_d = std::max(max_d, d);
        }
    }
    if (max_d < static_cast<float>(std::max(4.0, canopy_px * 0.25))) {
        return {};
    }

    const int k_peak = std::max(5, static_cast<int>(std::lround(canopy_px * 0.65)) | 1);
    const int rad = k_peak / 2;
    const float peak_min = std::max(4.5f, max_d * 0.52f);
    std::vector<std::uint8_t> peaks(sn, 0);
    for (int y = 0; y < sh; ++y) {
        const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(sw);
        for (int x = 0; x < sw; ++x) {
            const float dv = dist[off + static_cast<std::size_t>(x)];
            if (dv < peak_min) continue;
            bool is_max = true;
            const int ny0 = std::max(0, y - rad);
            const int ny1 = std::min(sh - 1, y + rad);
            const int nx0 = std::max(0, x - rad);
            const int nx1 = std::min(sw - 1, x + rad);
            for (int ny = ny0; ny <= ny1 && is_max; ++ny) {
                const auto noff = static_cast<std::size_t>(ny) * static_cast<std::size_t>(sw);
                for (int nx = nx0; nx <= nx1; ++nx) {
                    if (dist[noff + static_cast<std::size_t>(nx)] > dv) {
                        is_max = false;
                        break;
                    }
                }
            }
            if (is_max) {
                peaks[off + static_cast<std::size_t>(x)] = 1;
            }
        }
    }

    const LabeledCC pk_cc = connected_components_8(peaks, sw, sh);
    std::vector<Point> seeds;
    const double min_sep = canopy_px * 0.70;
    for (const auto& st : pk_cc.stats) {
        const int sx = std::clamp(static_cast<int>(std::lround(st.cx)), 0, sw - 1);
        const int sy = std::clamp(static_cast<int>(std::lround(st.cy)), 0, sh - 1);
        bool ok = true;
        for (const Point& o : seeds) {
            if (std::hypot(static_cast<double>(sx - o.x), static_cast<double>(sy - o.y)) < min_sep) {
                ok = false;
                break;
            }
        }
        if (ok) {
            seeds.push_back({sx, sy});
        }
    }

    if (seeds.size() < 2u) {
        // 矩形紧贴的竖/横排单树宽连片树冠距离脊平坦时，沿长轴等距切分回单棵树。
        const double short_s = static_cast<double>(std::min(sh, sw));
        const double long_s = static_cast<double>(std::max(sh, sw));
        if (short_s <= 1.38 * canopy_px && long_s >= 1.75 * canopy_px &&
            contour_solidity(sub_mask, sw, sh) >= 0.72) {
            const int k_seg = std::clamp(static_cast<int>(std::lround(long_s / std::max(8.0, canopy_px))), 2, 6);
            const double seg_len = long_s / static_cast<double>(k_seg);
            if (seg_len >= 0.68 * canopy_px && seg_len <= 1.38 * canopy_px) {
                const int min_a = std::max(16, static_cast<int>(std::lround(0.45 * canopy_px * canopy_px)));
                std::vector<std::vector<std::uint8_t>> parts_eq;
                parts_eq.reserve(static_cast<std::size_t>(k_seg));
                for (int s = 0; s < k_seg; ++s) {
                    const int c0 = static_cast<int>(std::lround(long_s * static_cast<double>(s) / static_cast<double>(k_seg)));
                    const int c1 = static_cast<int>(std::lround(long_s * static_cast<double>(s + 1) / static_cast<double>(k_seg)));
                    std::vector<std::uint8_t> pm(sn, 0);
                    int cnt = 0;
                    if (sh >= sw) {
                        for (int y = std::max(0, c0); y < std::min(sh, c1); ++y) {
                            const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(sw);
                            for (int x = 0; x < sw; ++x) {
                                if (sub_mask[off + static_cast<std::size_t>(x)] != 0) {
                                    pm[off + static_cast<std::size_t>(x)] = 1;
                                    ++cnt;
                                }
                            }
                        }
                    } else {
                        for (int y = 0; y < sh; ++y) {
                            const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(sw);
                            for (int x = std::max(0, c0); x < std::min(sw, c1); ++x) {
                                if (sub_mask[off + static_cast<std::size_t>(x)] != 0) {
                                    pm[off + static_cast<std::size_t>(x)] = 1;
                                    ++cnt;
                                }
                            }
                        }
                    }
                    if (cnt < min_a) {
                        return {};
                    }
                    parts_eq.push_back(std::move(pm));
                }
                return parts_eq;
            }
        }
        return {};
    }

    // 优先队列标记分水岭（按距离变换从高到低泛洪分割）。
    struct WsNode {
        float prio = 0.0f; // 越小越先扩展（max_d - dist）
        int idx = 0;
        int label = 0;
        bool operator>(const WsNode& rhs) const { return prio > rhs.prio; }
    };
    std::vector<int> markers(sn, 0);
    std::priority_queue<WsNode, std::vector<WsNode>, std::greater<WsNode>> pq;
    for (std::size_t i = 0; i < seeds.size(); ++i) {
        const int idx = seeds[i].y * sw + seeds[i].x;
        markers[static_cast<std::size_t>(idx)] = static_cast<int>(i + 1u);
        pq.push({max_d - dist[static_cast<std::size_t>(idx)], idx, static_cast<int>(i + 1u)});
    }
    static constexpr int kDx4[4] = {1, -1, 0, 0};
    static constexpr int kDy4[4] = {0, 0, 1, -1};
    while (!pq.empty()) {
        const WsNode cur = pq.top();
        pq.pop();
        const int cx = cur.idx % sw;
        const int cy = cur.idx / sw;
        for (int d = 0; d < 4; ++d) {
            const int nx = cx + kDx4[d];
            const int ny = cy + kDy4[d];
            if (nx < 0 || ny < 0 || nx >= sw || ny >= sh) continue;
            const auto nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(sw) + static_cast<std::size_t>(nx);
            if (sub_mask[nidx] == 0 || markers[nidx] != 0) continue;
            markers[nidx] = cur.label;
            pq.push({max_d - dist[nidx], static_cast<int>(nidx), cur.label});
        }
    }

    std::vector<std::vector<std::uint8_t>> parts;
    for (std::size_t i = 0; i < seeds.size(); ++i) {
        const int lbl = static_cast<int>(i + 1u);
        std::vector<std::uint8_t> pm(sn, 0);
        int cnt = 0;
        for (std::size_t k = 0; k < sn; ++k) {
            if (sub_mask[k] != 0 && markers[k] == lbl) {
                pm[k] = 1;
                ++cnt;
            }
        }
        if (cnt >= 16) {
            parts.push_back(std::move(pm));
        }
    }
    return (parts.size() >= 2u) ? parts : std::vector<std::vector<std::uint8_t>>{};
}

double estimate_canopy_scale(const std::vector<std::uint8_t>& canopy_mask,
                             int w,
                             int h,
                             double base_px) {
    const double base = std::max(10.0, base_px);
    const LabeledCC cc = connected_components_8(canopy_mask, w, h);
    const double lo_a = (base * 0.55) * (base * 0.55);
    const double hi_a = (base * 1.45) * (base * 1.45);
    std::vector<float> sizes;
    for (std::size_t i = 0; i < cc.stats.size(); ++i) {
        const auto& st = cc.stats[i];
        const double area = static_cast<double>(st.area);
        if (area < lo_a || area > hi_a || std::min(st.w, st.h) < 8) {
            continue;
        }
        const double ar = static_cast<double>(st.w) / static_cast<double>(std::max(1, st.h));
        if (ar < 0.80 || ar > 1.25) {
            continue;
        }
        const int cid = static_cast<int>(i + 1u);
        std::vector<std::uint8_t> sub(static_cast<std::size_t>(st.w * st.h), 0);
        for (int r = 0; r < st.h; ++r) {
            const auto loff = static_cast<std::size_t>(st.y + r) * static_cast<std::size_t>(w) +
                              static_cast<std::size_t>(st.x);
            const auto soff = static_cast<std::size_t>(r) * static_cast<std::size_t>(st.w);
            for (int c = 0; c < st.w; ++c) {
                if (cc.labels[loff + static_cast<std::size_t>(c)] == cid) {
                    sub[soff + static_cast<std::size_t>(c)] = 1;
                }
            }
        }
        if (contour_solidity(sub, st.w, st.h) >= 0.88) {
            sizes.push_back(static_cast<float>(std::sqrt(area)));
        }
    }
    if (sizes.size() >= 4u) {
        const double med = median_inplace(sizes);
        return std::clamp(med, std::max(10.0, base * 0.58), base * 1.32);
    }
    return base;
}

} // namespace petit::nav::voxel_detail
