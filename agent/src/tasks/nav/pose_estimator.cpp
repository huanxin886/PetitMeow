#include "petit/nav/pose_estimator.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "petit/common/vision/motion_observability.hpp"
#include "petit/nav/homography_stitch.hpp"
#include "petit/tasks.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit::nav {

namespace {

bool is_dynamic_water_pixel(std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    std::uint8_t h = 0, s = 0, v = 0;
    bgr_to_hsv_pixel(b, g, r, h, s, v);
    return h >= 85 && h <= 130 && s >= 55 && v >= 45;
}

Image ensure_gray8_local(const ImageView& view) {
    if (view.empty()) return {};
    return (view.channels() == 1) ? Image::from_view(view) : to_gray8(view);
}

double patch_zncc(const ImageView& prev_g,
                  const ImageView& cur_g,
                  const ImageView& mask,
                  int px,
                  int py,
                  int qx,
                  int qy,
                  int rad) {
    if (px - rad < 0 || py - rad < 0 || px + rad >= prev_g.width() || py + rad >= prev_g.height() ||
        qx - rad < 0 || qy - rad < 0 || qx + rad >= cur_g.width() || qy + rad >= cur_g.height()) {
        return -1.0;
    }
    const bool has_mask = !mask.empty() && mask.width() == prev_g.width() &&
                          mask.height() == prev_g.height() &&
                          mask.width() == cur_g.width() && mask.height() == cur_g.height();
    double sp = 0.0, sq = 0.0, spp = 0.0, sqq = 0.0, spq = 0.0;
    int cnt = 0;
    for (int dy = -rad; dy <= rad; dy += 2) {
        const std::uint8_t* pr = prev_g.row(py + dy);
        const std::uint8_t* qr = cur_g.row(qy + dy);
        const std::uint8_t* pmr = has_mask ? mask.row(py + dy) : nullptr;
        const std::uint8_t* qmr = has_mask ? mask.row(qy + dy) : nullptr;
        for (int dx = -rad; dx <= rad; dx += 2) {
            if (has_mask && (pmr[px + dx] == 0 || qmr[qx + dx] == 0)) continue;
            const double pv = static_cast<double>(pr[px + dx]);
            const double qv = static_cast<double>(qr[qx + dx]);
            sp += pv;
            sq += qv;
            spp += pv * pv;
            sqq += qv * qv;
            spq += pv * qv;
            ++cnt;
        }
    }
    if (cnt < 9) return -1.0;
    const double n = static_cast<double>(cnt);
    const double vp = spp - (sp * sp) / n;
    const double vq = sqq - (sq * sq) / n;
    if (vp <= 16.0 || vq <= 16.0) return -1.0;
    return std::clamp((spq - (sp * sq) / n) / std::sqrt(vp * vq), -1.0, 1.0);
}

struct Rigid2D {
    double cos_t = 1.0;
    double sin_t = 0.0;
    double tx = 0.0;
    double ty = 0.0;
    double d_yaw_deg = 0.0;
};

// 2D 刚体最小二乘拟合（Kabsch/Procrustes）：q ≈ R * (p - c) + c + t。
Rigid2D fit_rigid_2d(const std::vector<std::pair<Vec2d, Vec2d>>& pairs,
                     const std::vector<std::size_t>& indices,
                     Vec2d img_center) {
    Rigid2D out{};
    if (indices.empty()) return out;
    double pmx = 0.0, pmy = 0.0, qmx = 0.0, qmy = 0.0;
    for (std::size_t i : indices) {
        pmx += pairs[i].first.x;
        pmy += pairs[i].first.y;
        qmx += pairs[i].second.x;
        qmy += pairs[i].second.y;
    }
    const double inv = 1.0 / static_cast<double>(indices.size());
    pmx *= inv;
    pmy *= inv;
    qmx *= inv;
    qmy *= inv;

    double num = 0.0;
    double den = 0.0;
    for (std::size_t i : indices) {
        const double px = pairs[i].first.x - pmx;
        const double py = pairs[i].first.y - pmy;
        const double qx = pairs[i].second.x - qmx;
        const double qy = pairs[i].second.y - qmy;
        den += px * qx + py * qy;
        num += px * qy - py * qx;
    }
    double theta = 0.0;
    if (std::hypot(num, den) > 1e-6) theta = std::atan2(num, den);
    out.cos_t = std::cos(theta);
    out.sin_t = std::sin(theta);
    out.d_yaw_deg = normalize_angle_deg(theta * kRadToDeg);

    const double rpx = out.cos_t * (pmx - img_center.x) - out.sin_t * (pmy - img_center.y);
    const double rpy = out.sin_t * (pmx - img_center.x) + out.cos_t * (pmy - img_center.y);
    out.tx = (qmx - img_center.x) - rpx;
    out.ty = (qmy - img_center.y) - rpy;
    return out;
}

double masked_gray_std(const ImageView& gray, const ImageView& mask, double* out_mean) {
    double sum = 0.0, sum2 = 0.0;
    int cnt = 0;
    for (int y = 0; y < gray.height(); ++y) {
        const std::uint8_t* gr = gray.row(y);
        const std::uint8_t* mr = mask.row(y);
        for (int x = 0; x < gray.width(); ++x) {
            if (mr[x] != 0) {
                const double v = static_cast<double>(gr[x]);
                sum += v;
                sum2 += v * v;
                ++cnt;
            }
        }
    }
    if (cnt <= 1) {
        if (out_mean) *out_mean = 0.0;
        return 0.0;
    }
    const double mean = sum / static_cast<double>(cnt);
    if (out_mean) *out_mean = mean;
    const double var = std::max(0.0, sum2 / static_cast<double>(cnt) - mean * mean);
    return std::sqrt(var);
}

struct PatchSeed {
    int px = 0;
    int py = 0;
    double tex_std = 0.0;
};

} // namespace

Image VisualOdometry2D::build_valid_mask(const ImageView& frame) const {
    const int w = frame.width();
    const int h = frame.height();
    Image mask(w, h, PixelFormat::Gray8, 0);

    const int mx = std::clamp(static_cast<int>(std::lround(w * cfg_.hud_margin_x_ratio)), 0, w / 3);
    const int my = std::clamp(static_cast<int>(std::lround(h * cfg_.hud_margin_y_ratio)), 0, h / 3);
    const int cw = static_cast<int>(std::lround(w * cfg_.center_char_w_ratio));
    const int ch = static_cast<int>(std::lround(h * cfg_.center_char_h_ratio));
    const Rect center_box{(w - cw) / 2, (h - ch) / 2, cw, ch};

    const bool filter_water_hsv = cfg_.mask_dynamic_water_hsv && (frame.channels() >= 3);
    for (int y = my; y < h - my; ++y) {
        std::uint8_t* mr = mask.row(y);
        const std::uint8_t* sr = filter_water_hsv ? frame.row(y) : nullptr;
        const bool y_in_c = (y >= center_box.y && y < center_box.bottom());
        for (int x = mx; x < w - mx; ++x) {
            if (y_in_c && x >= center_box.x && x < center_box.right()) continue;
            if (filter_water_hsv) {
                const std::uint8_t* p = sr + static_cast<std::size_t>(x) *
                                                 static_cast<std::size_t>(frame.channels());
                if (is_dynamic_water_pixel(p[0], p[1], p[2])) continue;
            }
            mr[x] = 255;
        }
    }
    return mask;
}

VoObservation VisualOdometry2D::estimate(const ImageView& prev_frame,
                                         const ImageView& cur_frame,
                                         const ImageView& exclude_mask) const {
    VoObservation obs{};
    if (prev_frame.empty() || cur_frame.empty()) {
        obs.match_failed = true;
        return obs;
    }
    const int raw_w = std::min(prev_frame.width(), cur_frame.width());
    const int raw_h = std::min(prev_frame.height(), cur_frame.height());
    if (raw_w < 32 || raw_h < 32) {
        obs.match_failed = true;
        return obs;
    }

    // 大分辨率下采样至 <= 640x360 等效工作分辨率（兼顾吞吐与 32x32/48x48 空间分桶尺度）。
    Image pv_work, cv_work;
    double work_scale_x = 1.0;
    double work_scale_y = 1.0;
    if (raw_w > 640 || raw_h > 360) {
        const double s = std::min(640.0 / static_cast<double>(raw_w), 360.0 / static_cast<double>(raw_h));
        const int dw = std::max(32, static_cast<int>(std::lround(raw_w * s)));
        const int dh = std::max(32, static_cast<int>(std::lround(raw_h * s)));
        pv_work = resize(prev_frame.subview({0, 0, raw_w, raw_h}), dw, dh, InterpMode::Area);
        cv_work = resize(cur_frame.subview({0, 0, raw_w, raw_h}), dw, dh, InterpMode::Area);
        work_scale_x = static_cast<double>(dw) / static_cast<double>(raw_w);
        work_scale_y = static_cast<double>(dh) / static_cast<double>(raw_h);
    } else {
        pv_work = Image::from_view(prev_frame.subview({0, 0, raw_w, raw_h}));
        cv_work = Image::from_view(cur_frame.subview({0, 0, raw_w, raw_h}));
    }

    const int w = pv_work.width();
    const int h = pv_work.height();
    const double inv_sx = 1.0 / std::max(1e-6, work_scale_x);
    const double inv_sy = 1.0 / std::max(1e-6, work_scale_y);

    Image mask = build_valid_mask(pv_work.view());
    const Image mask_cur = build_valid_mask(cv_work.view());
    for (int y = 0; y < h; ++y) {
        std::uint8_t* mr = mask.row(y);
        const std::uint8_t* cr = mask_cur.row(y);
        for (int x = 0; x < w; ++x) {
            mr[x] = (mr[x] != 0 && cr[x] != 0) ? 255 : 0;
        }
    }
    if (!exclude_mask.empty()) {
        Image ex_resized;
        ImageView ex_view = exclude_mask;
        if (exclude_mask.width() != w || exclude_mask.height() != h) {
            ex_resized = resize(exclude_mask, w, h, InterpMode::Nearest);
            ex_view = ex_resized.view();
        }
        const int ex_ch = std::max(1, ex_view.channels());
        for (int y = 0; y < h; ++y) {
            std::uint8_t* mr = mask.row(y);
            const std::uint8_t* er = ex_view.row(y);
            for (int x = 0; x < w; ++x) {
                if (er[static_cast<std::size_t>(x) * static_cast<std::size_t>(ex_ch)] != 0) {
                    mr[x] = 0;
                }
            }
        }
    }

    const int mask_mx = std::clamp(static_cast<int>(std::lround(w * cfg_.hud_margin_x_ratio)), 0, w / 3);
    const int mask_my = std::clamp(static_cast<int>(std::lround(h * cfg_.hud_margin_y_ratio)), 0, h / 3);
    const int mask_cw = static_cast<int>(std::lround(w * cfg_.center_char_w_ratio));
    const int mask_ch = static_cast<int>(std::lround(h * cfg_.center_char_h_ratio));
    const Rect mask_center{(w - mask_cw) / 2, (h - mask_ch) / 2, mask_cw, mask_ch};
    int usable_px = 0;
    int valid_px = 0;
    for (int y = mask_my; y < h - mask_my; ++y) {
        const std::uint8_t* mr = mask.row(y);
        const bool y_in_c = (y >= mask_center.y && y < mask_center.bottom());
        for (int x = mask_mx; x < w - mask_mx; ++x) {
            if (y_in_c && x >= mask_center.x && x < mask_center.right()) continue;
            ++usable_px;
            if (mr[x] != 0) ++valid_px;
        }
    }
    obs.valid_mask_ratio = (usable_px > 0)
                               ? (static_cast<double>(valid_px) / static_cast<double>(usable_px))
                               : 0.0;
    const int req_cells = (obs.valid_mask_ratio < 0.35)
                              ? 2
                              : (obs.valid_mask_ratio < 0.55 ? std::min(cfg_.min_inlier_cells_48, 3)
                                                             : cfg_.min_inlier_cells_48);
    obs.required_inlier_cells = req_cells;

    const Image prev_g = ensure_gray8_local(pv_work.view());
    const Image cur_g = ensure_gray8_local(cv_work.view());

    double mean_p = 0.0, mean_c = 0.0;
    const double std_p = masked_gray_std(prev_g.view(), mask.view(), &mean_p);
    const double std_c = masked_gray_std(cur_g.view(), mask.view(), &mean_c);
    const double min_std = std::min(std_p, std_c);
    // 卡通低多边形画风下 70%+ 地面为平坦面片，全局中位 Laplacian 普遍 < 2.0；
    // 改用 P85 高分位拉普拉斯衡量真实稀疏边缘承载力（保留 min_std < 3.5 -> 0 拦截纯白常值帧）。
    const double lap_p = common::masked_laplacian_abs_percentile(prev_g.view(), mask.view(), 0.85);
    const double lap_c = common::masked_laplacian_abs_percentile(cur_g.view(), mask.view(), 0.85);
    const double lap_score = std::clamp(
        (std::min(lap_p, lap_c) - cfg_.low_tex_laplacian) /
            std::max(1e-3, cfg_.high_tex_laplacian - cfg_.low_tex_laplacian),
        0.0, 1.0);
    const double std_score = std::clamp((min_std - 3.5) / 18.0, 0.0, 1.0);
    obs.texture_score = (min_std < 3.5) ? 0.0 : std::clamp(0.55 * std_score + 0.45 * lap_score, 0.0, 1.0);

    // 纯白雪地 / 近常数画面直接把 w_vo 置 0 且标为 match_failed，避免误判撞墙。
    if (obs.texture_score <= 0.02) {
        obs.w_vo = 0.0;
        obs.valid = false;
        obs.match_failed = true;
        return obs;
    }

    // 对 mask 做 1 次 5x5 盒滤波软羽化（alpha ∈ [0,1]），消除硬阶跃边界导致的相位相关零位移锁死。
    std::vector<std::uint8_t> hbox(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* mr = mask.row(y);
        std::uint8_t* hr = hbox.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            int s = 0;
            for (int dx = -2; dx <= 2; ++dx) {
                s += (mr[std::clamp(x + dx, 0, w - 1)] != 0) ? 1 : 0;
            }
            hr[x] = static_cast<std::uint8_t>(s);
        }
    }

    Image mp(w, h, PixelFormat::Gray8, 0);
    Image mc(w, h, PixelFormat::Gray8, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* pr = prev_g.row(y);
        const std::uint8_t* cr = cur_g.row(y);
        std::uint8_t* dpr = mp.row(y);
        std::uint8_t* dcr = mc.row(y);
        for (int x = 0; x < w; ++x) {
            int sum25 = 0;
            for (int dy = -2; dy <= 2; ++dy) {
                const int ny = std::clamp(y + dy, 0, h - 1);
                sum25 += hbox[static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                              static_cast<std::size_t>(x)];
            }
            const double alpha = static_cast<double>(sum25) / 25.0;
            const double vp = alpha * static_cast<double>(pr[x]) + (1.0 - alpha) * mean_p;
            const double vc = alpha * static_cast<double>(cr[x]) + (1.0 - alpha) * mean_c;
            dpr[x] = static_cast<std::uint8_t>(std::clamp(std::lround(vp), 0L, 255L));
            dcr[x] = static_cast<std::uint8_t>(std::clamp(std::lround(vc), 0L, 255L));
        }
    }

    const auto pc = phase_correlate(mp.view(), mc.view());
    obs.response = pc.valid ? pc.response : 0.0;
    const int init_dx = pc.valid ? static_cast<int>(std::lround(pc.dx)) : 0;
    const int init_dy = pc.valid ? static_cast<int>(std::lround(pc.dy)) : 0;

    // 32x32（640x360 等效）空间分桶（每格 <= 3 块），防止单个高对比浮动 NPC/任务图标垄断 RANSAC。
    const double scale640_x = static_cast<double>(w) / 640.0;
    const double scale640_y = static_cast<double>(h) / 360.0;
    const double scale640 = std::min(scale640_x, scale640_y);
    const double cell32_w = std::max(8.0, static_cast<double>(std::max(8, cfg_.bucket_cell_640)) * scale640_x);
    const double cell32_h = std::max(8.0, static_cast<double>(std::max(8, cfg_.bucket_cell_640)) * scale640_y);
    const int max_per_bucket = std::max(1, cfg_.max_patches_per_bucket);

    const int prad = std::clamp(static_cast<int>(std::lround(cfg_.patch_radius * std::min(1.0, std::max(0.65, scale640)))),
                                4, std::min(w, h) / 6);
    const int srad = std::clamp(cfg_.search_radius, 2, std::min(w, h) / 4);
    const int mx = std::max(prad + 1, static_cast<int>(std::lround(w * cfg_.hud_margin_x_ratio)));
    const int my = std::max(prad + 1, static_cast<int>(std::lround(h * cfg_.hud_margin_y_ratio)));

    int sample_cols = std::clamp(std::max(cfg_.grid_cols * 2, 10), 6, 16);
    int sample_rows = std::clamp(std::max(cfg_.grid_rows * 2, 6), 4, 12);
    if (obs.valid_mask_ratio < 0.55) {
        sample_cols = std::max(sample_cols, 14);
        sample_rows = std::max(sample_rows, 10);
    }
    std::map<std::pair<int, int>, std::vector<PatchSeed>> buckets;

    const int patch_total = (2 * prad + 1) * (2 * prad + 1);
    for (int r = 0; r < sample_rows; ++r) {
        const int py = my + static_cast<int>(std::lround(
                                (r + 0.5) * static_cast<double>(std::max(1, h - 2 * my)) / sample_rows));
        for (int c = 0; c < sample_cols; ++c) {
            const int px = mx + static_cast<int>(std::lround(
                                    (c + 0.5) * static_cast<double>(std::max(1, w - 2 * mx)) / sample_cols));
            if (px < prad || py < prad || px + prad >= w || py + prad >= h) continue;
            if (mask.row(py)[px] == 0) continue;
            int patch_valid = 0;
            for (int dy = -prad; dy <= prad; ++dy) {
                const std::uint8_t* mr = mask.row(py + dy);
                for (int dx = -prad; dx <= prad; ++dx) {
                    if (mr[px + dx] != 0) ++patch_valid;
                }
            }
            if (static_cast<double>(patch_valid) < 0.70 * static_cast<double>(patch_total)) continue;
            const Rect pr{px - prad, py - prad, 2 * prad + 1, 2 * prad + 1};
            const double pstd = patch_gray_std(prev_g.view(), pr);
            if (pstd < 5.0) continue;
            const int bx = static_cast<int>(std::floor(static_cast<double>(px) / cell32_w));
            const int by = static_cast<int>(std::floor(static_cast<double>(py) / cell32_h));
            buckets[{bx, by}].push_back({px, py, pstd});
        }
    }

    std::vector<PatchSeed> seeds;
    seeds.reserve(48);
    for (auto& [cell, items] : buckets) {
        std::sort(items.begin(), items.end(), [](const PatchSeed& a, const PatchSeed& b) {
            return a.tex_std > b.tex_std;
        });
        const std::size_t keep = std::min(items.size(), static_cast<std::size_t>(max_per_bucket));
        for (std::size_t i = 0; i < keep; ++i) seeds.push_back(items[i]);
    }
    // 最多保留 32 个空间均匀高纹理块以控制移动端单帧耗时。
    if (seeds.size() > 32u) {
        std::vector<PatchSeed> slim;
        slim.reserve(32u);
        for (std::size_t i = 0; i < 32u; ++i) {
            slim.push_back(seeds[(i * seeds.size()) / 32u]);
        }
        seeds = std::move(slim);
    }

    std::vector<std::pair<Vec2d, Vec2d>> matches;
    std::vector<double> match_tex_stds;
    matches.reserve(seeds.size());
    match_tex_stds.reserve(seeds.size());
    const int tried = static_cast<int>(seeds.size());

    for (const PatchSeed& sd : seeds) {
        const int px = sd.px;
        const int py = sd.py;
        int best_qx = px + init_dx;
        int best_qy = py + init_dy;
        double best_s = -1.0;
        for (int oy = -srad; oy <= srad; oy += 2) {
            for (int ox = -srad; ox <= srad; ox += 2) {
                const double s = patch_zncc(prev_g.view(), cur_g.view(), mask.view(),
                                            px, py, px + init_dx + ox, py + init_dy + oy, prad);
                if (s > best_s) {
                    best_s = s;
                    best_qx = px + init_dx + ox;
                    best_qy = py + init_dy + oy;
                }
            }
        }
        int fx = best_qx;
        int fy = best_qy;
        for (int oy = -1; oy <= 1; ++oy) {
            for (int ox = -1; ox <= 1; ++ox) {
                if (ox == 0 && oy == 0) continue;
                const double s = patch_zncc(prev_g.view(), cur_g.view(), mask.view(),
                                            px, py, best_qx + ox, best_qy + oy, prad);
                if (s > best_s) {
                    best_s = s;
                    fx = best_qx + ox;
                    fy = best_qy + oy;
                }
            }
        }
        if (best_s >= 0.55) {
            matches.push_back({Vec2d{static_cast<double>(px), static_cast<double>(py)},
                               Vec2d{static_cast<double>(fx), static_cast<double>(fy)}});
            match_tex_stds.push_back(sd.tex_std);
        }
    }

    obs.total_patches = tried;
    const Vec2d center{w * 0.5, h * 0.5};
    bool rejected_spatial_cluster = false;

    if (matches.size() >= 2u) {
        std::vector<std::size_t> best_inliers;
        const std::size_t m = matches.size();
        for (std::size_t i = 0; i < m; ++i) {
            for (std::size_t j = i + 1u; j < m; ++j) {
                const double base_len = std::hypot(matches[j].first.x - matches[i].first.x,
                                                   matches[j].first.y - matches[i].first.y);
                if (base_len < 12.0) continue;
                const Rigid2D hyp = fit_rigid_2d(matches, {i, j}, center);
                std::vector<std::size_t> inl;
                for (std::size_t k = 0; k < m; ++k) {
                    const double rx = hyp.cos_t * (matches[k].first.x - center.x) -
                                      hyp.sin_t * (matches[k].first.y - center.y) + center.x + hyp.tx;
                    const double ry = hyp.sin_t * (matches[k].first.x - center.x) +
                                      hyp.cos_t * (matches[k].first.y - center.y) + center.y + hyp.ty;
                    if (std::hypot(rx - matches[k].second.x, ry - matches[k].second.y) <= 2.2) {
                        inl.push_back(k);
                    }
                }
                if (inl.size() > best_inliers.size()) best_inliers = std::move(inl);
            }
        }
        if (best_inliers.size() >= 2u) {
            // 自适应内点空间跨度门控：随有效陆地占比缩放最小分格数与跨度，低占比放宽时严控内点数与比例。
            const double cell48_w = std::max(12.0, 48.0 * scale640_x);
            const double cell48_h = std::max(12.0, 48.0 * scale640_y);
            const double span_scale = std::clamp(std::sqrt(obs.valid_mask_ratio / 0.65), 0.60, 1.0);
            const double min_span = cfg_.min_inlier_span_640 * scale640 * span_scale;
            std::set<std::pair<int, int>> inl_cells;
            double min_ix = 1e18, max_ix = -1e18, min_iy = 1e18, max_iy = -1e18;
            for (std::size_t idx : best_inliers) {
                const Vec2d& pt = matches[idx].first;
                inl_cells.insert({static_cast<int>(std::floor(pt.x / cell48_w)),
                                  static_cast<int>(std::floor(pt.y / cell48_h))});
                min_ix = std::min(min_ix, pt.x);
                max_ix = std::max(max_ix, pt.x);
                min_iy = std::min(min_iy, pt.y);
                max_iy = std::max(max_iy, pt.y);
            }
            const int n_cells = static_cast<int>(inl_cells.size());
            const double span_px = std::hypot(max_ix - min_ix, max_iy - min_iy);
            obs.inlier_cells = n_cells;
            obs.inlier_span_px = span_px * std::min(inv_sx, inv_sy);
            const double inl_ratio = static_cast<double>(best_inliers.size()) /
                                     static_cast<double>(std::max(1, tried));
            const bool relaxed_ok = (req_cells >= cfg_.min_inlier_cells_48) ||
                                    (best_inliers.size() >= 4u && inl_ratio >= 0.35);

            if (n_cells >= req_cells && span_px >= min_span && relaxed_ok) {
                const Rigid2D refined = fit_rigid_2d(matches, best_inliers, center);
                const double dx_raw = refined.tx * inv_sx;
                const double dy_raw = refined.ty * inv_sy;
                if (!std::isfinite(dx_raw) || !std::isfinite(dy_raw) ||
                    std::hypot(dx_raw, dy_raw) > cfg_.max_step_px) {
                    obs.valid = false;
                    obs.match_failed = true;
                    obs.w_vo = 0.0;
                    return obs;
                }
                // 1D 共线/孔径退化守卫（白线鱼塘纯雪地/平坦砖面仅有一条竖直直白线时）：
                // 若全部匹配内点几乎落于一条直线上（次轴标准差过小），沿线方向真实位移数学上不可观测，
                // 严禁把白线透视宽度自锁出的伪 (0,0) 当作有效静止（NoProgress）误触发 reseat/绕障屏蔽找鱼。
                if (std::hypot(dx_raw, dy_raw) < 2.5) {
                    double mx_i = 0.0;
                    double my_i = 0.0;
                    for (std::size_t idx : best_inliers) {
                        mx_i += matches[idx].first.x;
                        my_i += matches[idx].first.y;
                    }
                    const double inv_n = 1.0 / static_cast<double>(best_inliers.size());
                    mx_i *= inv_n;
                    my_i *= inv_n;
                    double cxx = 0.0;
                    double cxy = 0.0;
                    double cyy = 0.0;
                    for (std::size_t idx : best_inliers) {
                        const double ux = matches[idx].first.x - mx_i;
                        const double uy = matches[idx].first.y - my_i;
                        cxx += ux * ux;
                        cxy += ux * uy;
                        cyy += uy * uy;
                    }
                    cxx *= inv_n;
                    cxy *= inv_n;
                    cyy *= inv_n;
                    const double tr = cxx + cyy;
                    const double diff_c = cxx - cyy;
                    const double disc = std::max(0.0, diff_c * diff_c + 4.0 * cxy * cxy);
                    const double lambda_min_pos = std::max(0.0, 0.5 * (tr - std::sqrt(disc)));
                    const double minor_std = std::sqrt(lambda_min_pos);
                    if (minor_std < 14.0 * scale640) {
                        obs.valid = false;
                        obs.match_failed = true;
                        obs.w_vo = 0.0;
                        return obs;
                    }
                }
                obs.dx_px = dx_raw;
                obs.dy_px = dy_raw;
                obs.d_yaw_deg = refined.d_yaw_deg;
                obs.inliers = static_cast<int>(best_inliers.size());
                obs.inlier_ratio = inl_ratio;
                if (best_inliers.size() >= 4u) {
                    std::vector<double> inl_stds;
                    inl_stds.reserve(best_inliers.size());
                    for (std::size_t idx : best_inliers) {
                        inl_stds.push_back(match_tex_stds[idx]);
                    }
                    std::sort(inl_stds.begin(), inl_stds.end());
                    const std::size_t n_s = inl_stds.size();
                    const double inl_std = ((n_s & 1u) == 1u)
                                               ? inl_stds[n_s / 2u]
                                               : 0.5 * (inl_stds[n_s / 2u - 1u] + inl_stds[n_s / 2u]);
                    if (inl_std >= 8.0) {
                        obs.texture_score = std::max(
                            obs.texture_score,
                            std::clamp((inl_std - 5.0) / 20.0, 0.20, 0.60));
                    }
                }
                const double resp_conf = std::clamp(obs.response * 2.5, 0.0, 1.0);
                const double match_conf = std::clamp(0.65 * obs.inlier_ratio + 0.35 * resp_conf, 0.0, 1.0);
                obs.w_vo = std::clamp(cfg_.max_weight * obs.texture_score * match_conf,
                                      0.0, cfg_.max_weight);
                obs.valid = obs.w_vo > 0.01;
                obs.match_failed = !obs.valid;
                return obs;
            }
            // 内点高度聚集在单个小区域（典型浮动 NPC/任务图标），拒绝锁定且禁回退相位相关。
            rejected_spatial_cluster = true;
        }
    }

    if (rejected_spatial_cluster) {
        obs.valid = false;
        obs.match_failed = true;
        obs.w_vo = 0.0;
        return obs;
    }

    // 块匹配不足时回退 Hann 相位相关；弱响应下原点 (0,0) 极易为暗角/周期微噪锁死，绝不伪造零位移。
    if (pc.valid && pc.response >= 0.06) {
        const double pc_disp = std::hypot(pc.dx, pc.dy);
        if ((obs.valid_mask_ratio < 0.65 && pc_disp < 0.5) ||
            (pc_disp < 0.5 && pc.response < 0.18)) {
            obs.valid = false;
            obs.match_failed = true;
            obs.w_vo = 0.0;
            return obs;
        }
        const double dx_raw = pc.dx * inv_sx;
        const double dy_raw = pc.dy * inv_sy;
        if (!std::isfinite(dx_raw) || !std::isfinite(dy_raw) ||
            std::hypot(dx_raw, dy_raw) > cfg_.max_step_px) {
            obs.valid = false;
            obs.match_failed = true;
            obs.w_vo = 0.0;
            return obs;
        }
        obs.dx_px = dx_raw;
        obs.dy_px = dy_raw;
        obs.d_yaw_deg = 0.0;
        obs.inliers = 0;
        obs.inlier_ratio = std::clamp(pc.response * 1.5, 0.0, 0.55);
        const double resp_conf = std::clamp(pc.response * 2.2, 0.0, 1.0);
        obs.w_vo = std::clamp(cfg_.max_weight * 0.70 * obs.texture_score * resp_conf,
                              0.0, cfg_.max_weight);
        obs.valid = obs.w_vo > 0.01;
        obs.match_failed = !obs.valid;
        return obs;
    }

    obs.valid = false;
    obs.match_failed = true;
    return obs;
}

bool StallDetector::update(bool commanding_move, const VoObservation& vo) {
    last_sample_zero_motion_ = false;
    if (!commanding_move) {
        stuck_count_ = 0;
        return false;
    }
    // VO 失配、低纹理雪地或超限跳变严禁递增 stuck_count_，避免 1.2s 内误触发 hard_stalled。
    if (!vo.valid || vo.match_failed || vo.texture_score < min_texture_for_vo_) {
        return is_stalled();
    }
    const double disp = std::hypot(vo.dx_px, vo.dy_px);
    if (!std::isfinite(disp) || disp > max_step_px_) {
        return is_stalled();
    }
    if (disp < min_motion_px_) {
        ++stuck_count_;
        last_sample_zero_motion_ = true;
    } else {
        stuck_count_ = 0;
    }
    return is_stalled();
}

void PoseEstimator2D::reset_visual_window() noexcept {
    win_pred_dx_ = 0.0;
    win_pred_dy_ = 0.0;
    win_pred_dyaw_ = 0.0;
    win_has_pred_ = false;
}

void PoseEstimator2D::reset_inference_accumulators() noexcept {
    walk_sec_ = 0.0;
    sprint_sec_ = 0.0;
    cmd_dx_ = 0.0;
    cmd_dy_ = 0.0;
    cmd_path_len_ = 0.0;
    walk_dyaw_deg_ = 0.0;
    post_walk_dyaw_deg_ = 0.0;
    walk_after_turn_tiles_ = 0.0;
    max_abs_move_rel_deg_ = 0.0;
    had_stall_ = false;
    targets_since_anchor_ = 0;
}

void PoseEstimator2D::reset(double x, double y, double yaw_deg,
                            double sigma_xy, double sigma_yaw_deg,
                            bool yaw_known, bool has_anchor) {
    pose_.x = x;
    pose_.y = y;
    pose_.yaw_deg = normalize_angle_deg(yaw_deg);
    pose_.sigma_xy = std::max(0.0, sigma_xy);
    pose_.sigma_yaw_deg = std::max(0.0, sigma_yaw_deg);
    pose_.w_vo = 0.0;
    pose_.yaw_known = yaw_known;
    has_anchor_ = has_anchor;
    anchor_xy_ = has_anchor ? Vec2d{x, y} : Vec2d{0.0, 0.0};
    last_yaw_inferred_ = false;
    last_yaw_locked_ = false;
    reset_visual_window();
    reset_inference_accumulators();
}

double compute_effective_motion_dt(const MotionCommand& cmd, const CalibrationData& calib) noexcept {
    const double dt = std::isfinite(cmd.dt_s) ? std::max(0.0, cmd.dt_s) : 0.0;
    if (!cmd.moving || dt <= 0.0) {
        return 0.0;
    }
    double eff_dt = dt;
    if (cmd.decoupled_kinematics) {
        // 实机 cmd 150 标定解耦动力学：
        // - fresh start = 实际触控驻留 (65/80/100ms 随 reseat 自动跟踪) + 纯游戏起跑加速滞后 (~0.055s 步行 / ~0.030s 冲刺)；
        // - 身体转身成本 = 0.079s * (|pivot_deg| / 180°)，连续线性无阶跃、彻底消除旧版 0.195 + 0.10 二次扣除。
        if (cmd.is_fresh_start) {
            const double dwell = (std::isfinite(cmd.move_start_dwell_s) && cmd.move_start_dwell_s > 0.0)
                                     ? std::clamp(cmd.move_start_dwell_s, 0.0, 0.25)
                                     : 0.065;
            const double accel_lag = cmd.sprinting ? 0.030 : 0.055;
            eff_dt -= (dwell + accel_lag);
        }
        if (std::isfinite(cmd.pivot_deg) && std::abs(cmd.pivot_deg) > 1.0) {
            constexpr double kPivot180LagS = 0.079;
            eff_dt -= kPivot180LagS * std::clamp(std::abs(cmd.pivot_deg) / 180.0, 0.0, 1.0);
        }
    } else {
        if (cmd.is_fresh_start) {
            const double base_dead = (std::isfinite(calib.move_startup_deadtime_s) &&
                                      calib.move_startup_deadtime_s >= 0.0)
                                         ? std::min(0.5, calib.move_startup_deadtime_s)
                                         : 0.195;
            // 疾跑起步死区实测约步行死区的一半（~0.095s vs ~0.195s）。
            eff_dt -= cmd.sprinting ? std::min(0.095, base_dead) : base_dead;
        }
        if (std::isfinite(cmd.pivot_deg) && std::abs(cmd.pivot_deg) >= 45.0) {
            eff_dt -= 0.10;
        }
    }
    if (cmd.is_cliff_transition) {
        eff_dt -= 0.50;
    }
    return std::max(0.0, eff_dt);
}

Pose2D PoseEstimator2D::predict_and_fuse(const MotionCommand& cmd,
                                         const VoObservation* vo,
                                         const CalibrationData& calib) {
    const double dt = std::max(0.0, cmd.dt_s);
    const double dyaw_kin = cmd.camera_dx_px * calib.deg_per_camera_px;
    const double prev_yaw = pose_.yaw_deg;
    const double mid_yaw_rad = normalize_angle_deg(prev_yaw + dyaw_kin * 0.5) * kDegToRad;
    pose_.yaw_deg = normalize_angle_deg(prev_yaw + dyaw_kin);

    double dx_kin = 0.0;
    double dy_kin = 0.0;
    double step_kin = 0.0;
    const double mag = cmd.moving ? std::clamp(cmd.move_magnitude, 0.0, 1.0) : 0.0;
    if (cmd.moving && dt > 0.0 && mag > 0.15) {
        const double eff_speed_tiles_s = effective_motion_speed_tiles_s(calib, mag, cmd.sprinting);
        const double eff_dt = compute_effective_motion_dt(cmd, calib);
        const double move_rad = (pose_.yaw_deg + cmd.move_rel_deg) * kDegToRad;
        step_kin = eff_speed_tiles_s * eff_dt;
        // 0° 朝北 (-y)，+90° 朝东 (+x)。
        dx_kin = step_kin * std::sin(move_rad);
        dy_kin = -step_kin * std::cos(move_rad);
    }

    // 先推进运动学并跨 min_dt 窗口累计，待 VO 有效帧到达时一次性核销。
    pose_.x += dx_kin;
    pose_.y += dy_kin;
    win_pred_dx_ += dx_kin;
    win_pred_dy_ += dy_kin;
    win_pred_dyaw_ += dyaw_kin;
    win_has_pred_ = true;

    if (mag > 0.05 && dt > 0.0) {
        if (cmd.sprinting) {
            sprint_sec_ += dt * mag;
        } else {
            walk_sec_ += dt * mag;
        }
        cmd_dx_ += dx_kin;
        cmd_dy_ += dy_kin;
        cmd_path_len_ += step_kin;
        walk_dyaw_deg_ += dyaw_kin;
        max_abs_move_rel_deg_ = std::max(max_abs_move_rel_deg_,
                                         std::abs(normalize_angle_deg(cmd.move_rel_deg)));
        if (std::abs(post_walk_dyaw_deg_) > 8.0) {
            walk_after_turn_tiles_ += step_kin;
        }
    } else if (cmd_path_len_ > 0.0 && std::abs(dyaw_kin) > 1e-6) {
        post_walk_dyaw_deg_ += dyaw_kin;
    }

    double w_vo = 0.0;
    double applied_dyaw = dyaw_kin;
    double step_dist = step_kin;

    if (vo != nullptr) {
        const double eff_dx = win_has_pred_ ? win_pred_dx_ : dx_kin;
        const double eff_dy = win_has_pred_ ? win_pred_dy_ : dy_kin;
        const double eff_dyaw = win_has_pred_ ? win_pred_dyaw_ : dyaw_kin;
        reset_visual_window();

        if (vo->valid && !vo->match_failed && std::isfinite(vo->w_vo) && vo->w_vo > 0.0) {
            const bool vo_has_rot = (vo->inliers >= 4);
            const double vo_dyaw = vo_has_rot ? (-vo->d_yaw_deg) : 0.0;
            const bool has_cam_turn = (std::abs(eff_dyaw) >= 1.5);
            // 3D 俯斜视角转镜时水平地面光流易被误判为横移，反号或幅值不足 40% 时忽略 VO 保留运动学；
            // 纯直行无转镜指令时游戏相机偏航不会自发旋转，禁用 2D 平面光流 vo_dyaw 以杜绝透视发散/低纹理误拽航向。
            const bool turn_mismatch =
                has_cam_turn &&
                (!vo_has_rot || (vo_dyaw * eff_dyaw <= 0.0) || std::abs(vo_dyaw) < 0.40 * std::abs(eff_dyaw));
            if (!turn_mismatch) {
                w_vo = std::clamp(vo->w_vo, 0.0, 0.85);
                if (has_cam_turn && vo_has_rot) {
                    const double max_corr = std::min(10.0, 0.25 * std::abs(eff_dyaw));
                    const double yaw_corr =
                        std::clamp((w_vo * 0.5) * (vo_dyaw - eff_dyaw), -max_corr, max_corr);
                    pose_.yaw_deg = normalize_angle_deg(pose_.yaw_deg + yaw_corr);
                    applied_dyaw = eff_dyaw + yaw_corr;
                }
                if (vo->translation_enabled) {
                    // 画面内容向 (dx_px, dy_px) 平移 => 相机相对地面向 (-dx_px, -dy_px) 移动。
                    const double local_x = -vo->dx_px * calib.px_to_tile_vo;
                    const double local_y = -vo->dy_px * calib.px_to_tile_vo;
                    const double c = std::cos(mid_yaw_rad);
                    const double s = std::sin(mid_yaw_rad);
                    const double dx_vo = c * local_x - s * local_y;
                    const double dy_vo = s * local_x + c * local_y;
                    pose_.x += w_vo * (dx_vo - eff_dx);
                    pose_.y += w_vo * (dy_vo - eff_dy);
                    step_dist = std::hypot(eff_dx + w_vo * (dx_vo - eff_dx),
                                           eff_dy + w_vo * (dy_vo - eff_dy));
                }
            }
        }
    }

    pose_.w_vo = w_vo;

    const double vo_trust = std::clamp(w_vo / 0.85, 0.0, 1.0);
    // 锁镜头解耦动力学下（无转镜像素漂移），实机 cmd 150 证实 360° 航向漂移 0.000°、步距重复性 0.001m，
    // 采用紧致不确定度增长率，避免虚假 sigma 膨胀迫使高频开 M 图重同步。
    const bool locked_cam_step = cmd.decoupled_kinematics && (std::abs(applied_dyaw) < 1e-6);
    const double base_sigma_per_tile = locked_cam_step ? 0.012 : 0.045;
    const double low_tex_extra_per_tile = locked_cam_step ? 0.008 : 0.135;
    pose_.sigma_xy += step_dist * (base_sigma_per_tile + (1.0 - vo_trust) * low_tex_extra_per_tile);
    if (cmd.moving) {
        pose_.sigma_xy += dt * (locked_cam_step ? (0.002 + 0.003 * (1.0 - vo_trust))
                                                : (0.01 + 0.03 * (1.0 - vo_trust)));
    }
    pose_.sigma_yaw_deg = std::min(90.0, pose_.sigma_yaw_deg + std::abs(applied_dyaw) * (0.08 - 0.04 * vo_trust));
    return pose_;
}

bool PoseEstimator2D::try_soft_anchor(Vec2d anchor_xy,
                                      double min_neighbor_dist_tiles,
                                      double alpha) {
    if (!std::isfinite(min_neighbor_dist_tiles) || min_neighbor_dist_tiles <= 0.0) {
        if (!std::isinf(min_neighbor_dist_tiles) || min_neighbor_dist_tiles < 0.0) {
            return false;
        }
    }
    if (!(pose_.sigma_xy < kSoftAnchorGuardRatio * min_neighbor_dist_tiles)) {
        return false;
    }
    const double a = std::clamp(alpha, 0.0, 1.0);
    pose_.x += a * (anchor_xy.x - pose_.x);
    pose_.y += a * (anchor_xy.y - pose_.y);
    pose_.sigma_xy = std::max(0.12, pose_.sigma_xy * (1.0 - 0.5 * a));
    reset_visual_window();
    return true;
}

void PoseEstimator2D::apply_map_anchor(double x, double y, double yaw_deg,
                                       double sigma_xy, double sigma_yaw_deg,
                                       bool yaw_known) {
    double nyaw = normalize_angle_deg(yaw_deg);
    double eff_sy = std::max(0.0, sigma_yaw_deg);
    last_yaw_inferred_ = false;
    last_yaw_locked_ = false;
    const bool heading_unknown = (!pose_.yaw_known) || (!yaw_known);
    const bool had_non_forward_move = (max_abs_move_rel_deg_ > 15.0);
    const bool had_in_place_cam_turn = (std::abs(post_walk_dyaw_deg_) > 15.0);
    const bool body_decoupled_from_camera = had_non_forward_move || had_in_place_cam_turn;

    // 真机物理实测：M 图橙色箭头代表角色身体朝向 (body_yaw)，绝非相机镜头朝向 (camera_yaw)。
    // 任意摇杆推角（含斜推/倒推）或停步后原地转镜下，只要锚点间无卡墙且净位移足够，直接利用模型预期方位
    // pred_bearing = atan2(cmd_dx_, -cmd_dy_) 与实际位移方位 real_bearing = atan2(real_dx, -real_dy)
    // 之差精确反推真实相机航向：inferred = pose_.yaw_deg + angle_diff(real_bearing, pred_bearing)。
    // 若已掌握可靠相机航向（pose_.yaw_known==true），提高直行度与转镜门槛，避免弯曲多段路径用弦线歪推覆写正确航向。
    const double cmd_net = std::hypot(cmd_dx_, cmd_dy_);
    const double min_straightness = pose_.yaw_known ? 0.94 : 0.80;
    const double max_mid_walk_dyaw = pose_.yaw_known ? 25.0 : 95.0;
    const bool can_infer =
        has_anchor_ && !had_stall_ && targets_since_anchor_ == 0 &&
        (walk_sec_ + sprint_sec_) >= 0.30 && cmd_path_len_ >= 0.45 &&
        (cmd_net / std::max(1e-6, cmd_path_len_)) >= min_straightness &&
        walk_after_turn_tiles_ <= 0.60 &&
        std::abs(walk_dyaw_deg_) <= max_mid_walk_dyaw && std::abs(post_walk_dyaw_deg_) <= 95.0;

    if (can_infer) {
        const double real_dx = x - anchor_xy_.x;
        const double real_dy = y - anchor_xy_.y;
        const double real_net = std::hypot(real_dx, real_dy);
        const double progress_ratio = real_net / std::max(1e-6, cmd_net);
        // 实测锯齿水崖 |off|<=45° 时死停(0.00~0.10)，60°~75° 时衰减滑移(0.17~0.54)；
        // 平直悬崖实抓 cmd 150 遵守 v_slide = v_free * sin(θ)，45° 斜撞完成率达 0.707 且方位角错 45°！
        // 阈值提至 0.78 可同时拦截锯齿崖与平直崖 <=45° 滑墙，杜绝墙面切线方位角覆写相机航向；
        // 上界 max(8.5, 2.2 * cmd_net) 兼顾未标定 1.30->4.85 首步速差，同时彻底拦截误锚点引发的异常瞬移向量反推假航向。
        const double max_plausible_net = std::max(8.5, 2.2 * cmd_net);
        if (real_net >= 0.45 && progress_ratio >= 0.78 && real_net <= max_plausible_net) {
            const double pred_bearing = normalize_angle_deg(std::atan2(cmd_dx_, -cmd_dy_) * kRadToDeg);
            const double real_bearing = normalize_angle_deg(std::atan2(real_dx, -real_dy) * kRadToDeg);
            const double inferred = normalize_angle_deg(
                pose_.yaw_deg + angle_diff_deg(real_bearing, pred_bearing));
            // 按位移基线动态估算几何方位角不确定度：短步受定位抖动与转身滞后影响大（实抓 ~0.4 格可达 16°~25°），长步收敛至 <5°。
            const double geo_sigma_deg = std::clamp(
                std::atan2(std::max(0.15, sigma_xy), real_net) * kRadToDeg, 4.0, 35.0);
            if (heading_unknown) {
                nyaw = inferred;
                last_yaw_inferred_ = true;
                eff_sy = std::min(eff_sy, std::max(6.0, geo_sigma_deg));
            } else if (body_decoupled_from_camera) {
                nyaw = inferred;
                last_yaw_inferred_ = true;
                eff_sy = std::min(eff_sy, std::max(8.0, geo_sigma_deg));
            } else if (real_net >= 0.85 &&
                       std::abs(walk_dyaw_deg_) <= 45.0 &&
                       std::abs(post_walk_dyaw_deg_) <= 8.0 &&
                       std::abs(angle_diff_deg(inferred, nyaw)) >= ((real_net >= 2.0) ? 15.0 : 35.0)) {
                nyaw = inferred;
                last_yaw_inferred_ = true;
                eff_sy = std::max(6.0, geo_sigma_deg);
            }
        }
    }

    // 核心防反走锁：未触发位移反推时，若刚斜推/倒推摇杆或停步原地转镜（橙箭头仍留旧身体朝向）或传入航向未知，
    // 严禁用身体箭头覆写已知的 pose_.yaw_deg！
    // 但若无卡滞且硬锚点相对预测位姿出现大残差（> max(5.0, 0.35 * cmd_net)，等效航向偏离 > ~20°），
    // 说明旧航向已被实测位置证伪，必须解锁并标为 yaw_known=false 以触发前探重新标定真相机航向。
    const double pos_residual = std::hypot(x - pose_.x, y - pose_.y);
    // 重度滑墙或偏航失真保护：常规无卡滞时 > max(5.0, 0.35*cmd_net) 解锁；
    // 即便此前发生卡滞，只要硬锚残差仍 > max(5.0, 0.50*cmd_net)，也说明旧航向已被证伪，必须解锁触发前探重标。
    const bool massive_drift =
        has_anchor_ && !last_yaw_inferred_ &&
        ((!had_stall_ && cmd_net >= 4.0 && pos_residual > std::max(5.0, 0.35 * cmd_net)) ||
         (pos_residual > std::max(5.0, 0.50 * cmd_net)));
    bool next_yaw_known = last_yaw_inferred_ ? true : (yaw_known || pose_.yaw_known);
    if (massive_drift) {
        nyaw = yaw_known ? normalize_angle_deg(yaw_deg) : pose_.yaw_deg;
        eff_sy = std::max(eff_sy, 35.0);
        next_yaw_known = false;
        last_yaw_locked_ = false;
    } else if (!last_yaw_inferred_ && pose_.yaw_known && (!yaw_known || body_decoupled_from_camera)) {
        nyaw = pose_.yaw_deg;
        last_yaw_locked_ = true;
    }

    pose_.x = x;
    pose_.y = y;
    pose_.yaw_deg = nyaw;
    pose_.sigma_xy = std::max(0.0, sigma_xy);
    pose_.sigma_yaw_deg = eff_sy;
    pose_.yaw_known = next_yaw_known;
    has_anchor_ = true;
    anchor_xy_ = {x, y};
    reset_inference_accumulators();
    reset_visual_window();
}

ReprobePolicy::ReprobePolicy(int targets_per_reprobe,
                             double sigma_reprobe_thresh,
                             int jump_fail_thresh)
    : targets_per_reprobe_(std::clamp(targets_per_reprobe,
                                      kMinTargetsPerReprobe,
                                      kMaxTargetsPerReprobe)),
      sigma_reprobe_thresh_(std::max(0.2, sigma_reprobe_thresh)),
      jump_fail_thresh_(std::max(1, jump_fail_thresh)) {}

ReprobeReason ReprobePolicy::evaluate(const ReprobeSignals& s) const {
    if (s.stalled) return ReprobeReason::Stalled;
    if (s.consecutive_jump_fails >= jump_fail_thresh_) return ReprobeReason::JumpFailures;
    if (s.target_missing) return ReprobeReason::TargetMissing;
    if (s.sigma_xy >= sigma_reprobe_thresh_) return ReprobeReason::SigmaExceeded;
    if (s.targets_since_reprobe >= targets_per_reprobe_) return ReprobeReason::TargetInterval;
    return ReprobeReason::None;
}

std::vector<MapSwipeCmd> plan_directed_map_swipes(Vec2d predicted_tile_xy,
                                                  const IslandMeta& meta,
                                                  int view_w_px,
                                                  int view_h_px,
                                                  double safe_margin_ratio) {
    std::vector<MapSwipeCmd> swipes;
    if (view_w_px <= 0 || view_h_px <= 0) return swipes;
    const double pano_w = (meta.pano_w > 0)
                              ? static_cast<double>(meta.pano_w)
                              : (static_cast<double>(meta.grid_w) * meta.tile_size_px);
    const double pano_h = (meta.pano_h > 0)
                              ? static_cast<double>(meta.pano_h)
                              : (static_cast<double>(meta.grid_h) * meta.tile_size_px);
    if (pano_w <= 1.0 || pano_h <= 1.0) return swipes;

    const Vec2d pred_px = meta.tile_to_px(predicted_tile_xy.x, predicted_tile_xy.y);
    const double dx_world = pred_px.x - pano_w * 0.5;
    const double dy_world = pred_px.y - pano_h * 0.5;

    const double safe_half_w = view_w_px * std::clamp(safe_margin_ratio, 0.15, 0.48);
    const double safe_half_h = view_h_px * std::clamp(safe_margin_ratio, 0.15, 0.48);
    if (std::abs(dx_world) <= safe_half_w && std::abs(dy_world) <= safe_half_h) {
        return swipes;
    }

    const double max_drag_x = view_w_px * 0.56;
    const double max_drag_y = view_h_px * 0.56;
    const double steps_needed = std::max(std::abs(dx_world) / std::max(1.0, max_drag_x),
                                         std::abs(dy_world) / std::max(1.0, max_drag_y));
    const int n = (steps_needed <= 1.05) ? 1 : 2;
    const double step_wx = dx_world / static_cast<double>(n);
    const double step_wy = dy_world / static_cast<double>(n);
    const double cx = view_w_px * 0.5;
    const double cy = view_h_px * 0.5;

    for (int i = 0; i < n; ++i) {
        const double fx = std::clamp(cx + step_wx * 0.5, view_w_px * 0.14, view_w_px * 0.86);
        const double fy = std::clamp(cy + step_wy * 0.5, view_h_px * 0.16, view_h_px * 0.84);
        const double tx = std::clamp(cx - step_wx * 0.5, view_w_px * 0.14, view_w_px * 0.86);
        const double ty = std::clamp(cy - step_wy * 0.5, view_h_px * 0.16, view_h_px * 0.84);
        swipes.push_back({{static_cast<int>(std::lround(fx)), static_cast<int>(std::lround(fy))},
                          {static_cast<int>(std::lround(tx)), static_cast<int>(std::lround(ty))},
                          280});
    }
    return swipes;
}

std::vector<MapSwipeCmd> plan_spiral_map_swipes(int max_rings,
                                                int view_w_px,
                                                int view_h_px,
                                                double step_ratio) {
    std::vector<MapSwipeCmd> out;
    const int rings = std::clamp(max_rings, 1, 3);
    const double r = std::clamp(step_ratio, 0.25, 0.70);
    const int sx = static_cast<int>(std::lround(view_w_px * r * 0.5));
    const int sy = static_cast<int>(std::lround(view_h_px * r * 0.5));
    const int cx = view_w_px / 2;
    const int cy = view_h_px / 2;

    static constexpr int kDirX[4] = {1, 0, -1, 0};
    static constexpr int kDirY[4] = {0, 1, 0, -1};
    int dir = 0;
    const int total_steps = (2 * rings + 1) * (2 * rings + 1) - 1;
    int leg_len = 1;
    while (static_cast<int>(out.size()) < total_steps) {
        for (int rep = 0; rep < 2 && static_cast<int>(out.size()) < total_steps; ++rep) {
            for (int k = 0; k < leg_len && static_cast<int>(out.size()) < total_steps; ++k) {
                const int dx = kDirX[dir] * sx;
                const int dy = kDirY[dir] * sy;
                out.push_back({{cx + dx, cy + dy}, {cx - dx, cy - dy}, 260});
            }
            dir = (dir + 1) % 4;
        }
        ++leg_len;
    }
    return out;
}

void sanitize_calibration(CalibrationData& calib) {
    if (!std::isfinite(calib.v_walk) || calib.v_walk <= 0.0) {
        calib.v_walk = 1.30;
    } else {
        calib.v_walk = std::clamp(calib.v_walk, 0.5, 8.0);
    }

    if (!std::isfinite(calib.v_slow_walk) || calib.v_slow_walk <= 0.0) {
        calib.v_slow_walk = std::clamp(calib.v_walk * (0.75 / 1.30), 0.25, calib.v_walk);
    } else {
        calib.v_slow_walk = std::clamp(calib.v_slow_walk, 0.25, calib.v_walk);
    }

    if (!std::isfinite(calib.v_sprint) || calib.v_sprint <= 0.0) {
        calib.v_sprint = std::clamp(calib.v_walk * (1.82 / 1.30), calib.v_walk, 12.0);
    } else {
        calib.v_sprint = std::clamp(calib.v_sprint, calib.v_walk, 12.0);
    }

    if (!std::isfinite(calib.deg_per_camera_px) || calib.deg_per_camera_px <= 1e-6) {
        calib.deg_per_camera_px = 0.215;
    } else {
        calib.deg_per_camera_px = std::clamp(calib.deg_per_camera_px, 0.08, 0.45);
    }

    if (!std::isfinite(calib.px_to_tile_vo) || calib.px_to_tile_vo <= 1e-5 || calib.px_to_tile_vo > 0.25) {
        calib.px_to_tile_vo = 0.015;
    }
    if (!std::isfinite(calib.move_startup_deadtime_s) || calib.move_startup_deadtime_s < 0.0 ||
        calib.move_startup_deadtime_s > 0.5) {
        calib.move_startup_deadtime_s = 0.195;
    }
    if (!std::isfinite(calib.arrow_foot_offset_px) || calib.arrow_foot_offset_px < 0.0 ||
        calib.arrow_foot_offset_px > 80.0) {
        calib.arrow_foot_offset_px = 18.0;
    }
}

void ema_update_calibration(CalibrationData& calib,
                            double expected_dist_tiles,
                            double measured_dist_tiles,
                            double expected_dyaw_deg,
                            double measured_dyaw_deg,
                            double alpha,
                            bool sprinting) {
    const double a = std::clamp(alpha, 0.02, 0.60);
    if (std::isfinite(expected_dist_tiles) && std::isfinite(measured_dist_tiles) &&
        expected_dist_tiles >= 0.5 && measured_dist_tiles >= 0.2) {
        const double ratio = std::clamp(measured_dist_tiles / expected_dist_tiles, 0.65, 1.45);
        double& v_ref = sprinting ? calib.v_sprint : calib.v_walk;
        const double updated = v_ref * (1.0 - a) + (v_ref * ratio) * a;
        v_ref = sprinting ? std::clamp(updated, calib.v_walk, 12.0) : std::clamp(updated, 0.5, 8.0);
    }
    if (std::isfinite(expected_dyaw_deg) && std::isfinite(measured_dyaw_deg) &&
        std::abs(expected_dyaw_deg) >= 8.0 && (expected_dyaw_deg * measured_dyaw_deg) > 0.0) {
        const double ratio = std::clamp(std::abs(measured_dyaw_deg) / std::abs(expected_dyaw_deg),
                                        0.65, 1.45);
        const double updated = calib.deg_per_camera_px * (1.0 - a) +
                               (calib.deg_per_camera_px * ratio) * a;
        calib.deg_per_camera_px = std::clamp(updated, 0.08, 0.45);
    }
}

namespace {

double compute_sorted_median(const std::vector<double>& sorted) noexcept {
    if (sorted.empty()) return 0.0;
    const std::size_t n = sorted.size();
    if ((n & 1u) == 1u) {
        return sorted[n / 2u];
    }
    return 0.5 * (sorted[n / 2u - 1u] + sorted[n / 2u]);
}

double compute_sorted_trimmed_mean(const std::vector<double>& sorted, double trim_ratio) noexcept {
    if (sorted.empty()) return 0.0;
    const std::size_t n = sorted.size();
    const double r = std::clamp(trim_ratio, 0.0, 0.40);
    std::size_t k = static_cast<std::size_t>(std::floor(static_cast<double>(n) * r));
    if (k * 2u >= n) {
        k = (n > 2u) ? ((n - 1u) / 2u) : 0u;
    }
    double sum = 0.0;
    const std::size_t count = n - 2u * k;
    for (std::size_t i = k; i < n - k; ++i) {
        sum += sorted[i];
    }
    return sum / static_cast<double>(std::max<std::size_t>(1u, count));
}

} // namespace

SymmetricYawCalibrator::SymmetricYawCalibrator(SymmetricYawCalibConfig cfg)
    : cfg_(std::move(cfg)) {
    cfg_.min_valid_deg = std::max(1.0, cfg_.min_valid_deg);
    cfg_.min_deg_per_px = std::clamp(cfg_.min_deg_per_px, 0.02, 0.30);
    cfg_.max_deg_per_px = std::clamp(cfg_.max_deg_per_px, cfg_.min_deg_per_px + 0.05, 1.0);
    cfg_.mad_sigma_thresh = std::clamp(cfg_.mad_sigma_thresh, 1.5, 6.0);
    cfg_.trim_ratio = std::clamp(cfg_.trim_ratio, 0.0, 0.40);
}

void SymmetricYawCalibrator::reset() {
    samples_.clear();
    max_roundtrip_err_deg_ = 0.0;
}

bool SymmetricYawCalibrator::add_sample(double dx_720, double measured_dyaw_deg) {
    SymmetricYawSample s{};
    s.dx_720 = dx_720;
    s.measured_dyaw = measured_dyaw_deg;
    const bool finite_ok = std::isfinite(dx_720) && std::isfinite(measured_dyaw_deg);
    const bool mag_ok = finite_ok && (std::abs(dx_720) >= 20.0) && (std::abs(measured_dyaw_deg) >= cfg_.min_valid_deg);
    const bool sign_ok = mag_ok && ((dx_720 * measured_dyaw_deg) > 0.0);
    if (sign_ok) {
        const double dpp = std::abs(measured_dyaw_deg) / std::abs(dx_720);
        s.deg_per_px = dpp;
        s.accepted = (dpp >= cfg_.min_deg_per_px && dpp <= cfg_.max_deg_per_px);
    }
    samples_.push_back(s);
    return s.accepted;
}

void SymmetricYawCalibrator::add_roundtrip_pair(double abs_dx_720,
                                                double pos_dyaw_deg,
                                                double neg_dyaw_deg) {
    const double dx = std::abs(abs_dx_720);
    const bool ok_pos = add_sample(+dx, pos_dyaw_deg);
    const bool ok_neg = add_sample(-dx, neg_dyaw_deg);
    if (ok_pos && ok_neg && std::isfinite(pos_dyaw_deg) && std::isfinite(neg_dyaw_deg)) {
        const double rt_err = std::abs(normalize_angle_deg(pos_dyaw_deg + neg_dyaw_deg));
        max_roundtrip_err_deg_ = std::max(max_roundtrip_err_deg_, rt_err);
    }
}

SymmetricYawCalibResult SymmetricYawCalibrator::finalize() const {
    SymmetricYawCalibResult out{};
    out.samples = samples_;
    out.total_samples = static_cast<int>(samples_.size());
    out.max_roundtrip_err_deg = max_roundtrip_err_deg_;

    std::vector<double> valid_vals;
    valid_vals.reserve(samples_.size());
    for (const auto& s : samples_) {
        if (s.accepted) {
            valid_vals.push_back(s.deg_per_px);
        }
    }
    if (valid_vals.empty()) {
        return out;
    }

    std::vector<double> sorted_all = valid_vals;
    std::sort(sorted_all.begin(), sorted_all.end());
    const double raw_med = compute_sorted_median(sorted_all);

    // 使用 MAD（中位数绝对偏差）剔除单次系统调度抖动或卡顿引起的离群尖峰。
    std::vector<double> abs_devs;
    abs_devs.reserve(sorted_all.size());
    for (double v : sorted_all) {
        abs_devs.push_back(std::abs(v - raw_med));
    }
    std::sort(abs_devs.begin(), abs_devs.end());
    const double mad = compute_sorted_median(abs_devs);
    // 即使所有正常样本高度一致（mad 极小），保留 >= 6% 相对宽容带防止把微小量化误差误判离群。
    const double robust_sigma = std::max(1.4826 * mad, raw_med * 0.025);
    const double outlier_lim = cfg_.mad_sigma_thresh * robust_sigma;

    std::vector<double> inliers;
    std::vector<double> pos_inliers;
    std::vector<double> neg_inliers;
    inliers.reserve(sorted_all.size());
    for (auto& s : out.samples) {
        if (!s.accepted) continue;
        if (sorted_all.size() >= 3u && std::abs(s.deg_per_px - raw_med) > outlier_lim) {
            s.accepted = false;
            ++out.rejected_outliers;
            continue;
        }
        inliers.push_back(s.deg_per_px);
        if (s.dx_720 > 0.0) {
            pos_inliers.push_back(s.deg_per_px);
        } else {
            neg_inliers.push_back(s.deg_per_px);
        }
    }

    if (inliers.empty()) {
        inliers = sorted_all;
    }
    std::sort(inliers.begin(), inliers.end());
    std::sort(pos_inliers.begin(), pos_inliers.end());
    std::sort(neg_inliers.begin(), neg_inliers.end());

    out.accepted_samples = static_cast<int>(inliers.size());
    out.median_deg_per_px = compute_sorted_median(inliers);
    out.trimmed_mean_deg_per_px = compute_sorted_trimmed_mean(inliers, cfg_.trim_ratio);
    out.pos_median_deg_per_px = compute_sorted_median(pos_inliers);
    out.neg_median_deg_per_px = compute_sorted_median(neg_inliers);

    // 左右方向均有内点时优先平衡两侧中位数与全集截尾均值，进一步消除左右微小系统偏置。
    double est = 0.5 * (out.median_deg_per_px + out.trimmed_mean_deg_per_px);
    if (!pos_inliers.empty() && !neg_inliers.empty()) {
        const double sym_mid = 0.5 * (out.pos_median_deg_per_px + out.neg_median_deg_per_px);
        est = 0.5 * (sym_mid + out.trimmed_mean_deg_per_px);
    }
    out.deg_per_camera_px = std::clamp(est, cfg_.min_deg_per_px, cfg_.max_deg_per_px);
    out.ok = (out.accepted_samples >= 2);
    return out;
}

SymmetricYawCalibResult run_symmetric_yaw_calibration(
    TaskContext& ctx,
    VirtualJoystick& joy,
    const std::function<std::optional<double>()>& measure_yaw_fn,
    const SymmetricYawCalibConfig& cfg) {
    SymmetricYawCalibrator cal(cfg);
    if (!measure_yaw_fn || ctx.should_stop()) {
        return cal.finalize();
    }
    auto cur_yaw = measure_yaw_fn();
    if (!cur_yaw.has_value() || !std::isfinite(*cur_yaw)) {
        return cal.finalize();
    }

    const double settle_s = std::clamp(cfg.settle_s, 0.0, 1.0);
    for (double raw_dx : cfg.test_dx_720) {
        if (ctx.should_stop()) break;
        const double amp = std::clamp(std::abs(raw_dx), 30.0, 200.0);

        if (!joy.drag_camera(+amp, 0.0, 8, 0.020, /*resume_move=*/false)) {
            break;
        }
        if (ctx.clock && settle_s > 1e-4 && !ctx.should_stop()) {
            ctx.clock->sleep_s(settle_s);
        }
        if (ctx.should_stop()) break;
        const auto after_pos = measure_yaw_fn();
        if (!after_pos.has_value() || !std::isfinite(*after_pos)) {
            continue;
        }
        const double pos_dyaw = angle_diff_deg(*after_pos, *cur_yaw);
        cur_yaw = after_pos;

        if (!joy.drag_camera(-amp, 0.0, 8, 0.020, /*resume_move=*/false)) {
            cal.add_sample(+amp, pos_dyaw);
            break;
        }
        if (ctx.clock && settle_s > 1e-4 && !ctx.should_stop()) {
            ctx.clock->sleep_s(settle_s);
        }
        if (ctx.should_stop()) {
            cal.add_sample(+amp, pos_dyaw);
            break;
        }
        const auto after_neg = measure_yaw_fn();
        if (!after_neg.has_value() || !std::isfinite(*after_neg)) {
            cal.add_sample(+amp, pos_dyaw);
            continue;
        }
        const double neg_dyaw = angle_diff_deg(*after_neg, *cur_yaw);
        cur_yaw = after_neg;
        cal.add_roundtrip_pair(amp, pos_dyaw, neg_dyaw);
    }

    SymmetricYawCalibResult res = cal.finalize();
    if (res.ok) {
        joy.set_calibrated_deg_per_camera_px720(res.deg_per_camera_px);
        set_global_calibrated_deg_per_camera_px720(res.deg_per_camera_px);
    }
    return res;
}

} // namespace petit::nav
