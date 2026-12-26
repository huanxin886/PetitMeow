#include "petit/water_vision.hpp"
#include "water_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "petit/illuminant.hpp"

namespace petit {

using namespace water_detail;

bool is_map_overlay_frame(const ImageView& frame_bgr) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const int w = frame_bgr.width();
    const int h = frame_bgr.height();
    const int y0 = static_cast<int>(h * 0.91);
    const int y1 = std::max(y0 + 1, static_cast<int>(h * 0.98));
    const int x0 = static_cast<int>(w * 0.08);
    const int x1 = std::max(x0 + 1, static_cast<int>(w * 0.85));
    const Image crop = to_bgr24(frame_bgr.subview({x0, y0, x1 - x0, y1 - y0}));
    if (crop.width() < 8 || crop.height() < 4) return false;
    const Image small = resize(crop.view(), std::min(crop.width(), 160), std::min(crop.height(), 24), InterpMode::Area);
    const Image hsv = bgr_to_hsv(small.view());
    const Image gray = to_gray8(small.view());

    int total = 0, dark_flat = 0, bar_color = 0;
    double sum_v = 0.0, sum_v2 = 0.0;
    for (int y = 0; y < small.height(); ++y) {
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        for (int x = 0; x < small.width(); ++x) {
            ++total;
            const int b = br[x * 3 + 0], g = br[x * 3 + 1], r = br[x * 3 + 2];
            const int s = hr[x * 3 + 1], v = hr[x * 3 + 2];
            sum_v += v;
            sum_v2 += v * v;
            if (s <= 55 && v >= 25 && v <= 88) ++dark_flat;
            if (std::abs(b - 59) <= 8 && std::abs(g - 64) <= 8 && std::abs(r - 65) <= 8 && r >= b) {
                ++bar_color;
            }
        }
    }
    if (total == 0) return false;
    const double mean_v = sum_v / total;
    const double std_v = std::sqrt(std::max(0.0, sum_v2 / total - mean_v * mean_v));
    if (static_cast<double>(dark_flat) / total < 0.68) return false;
    if (static_cast<double>(bar_color) / total < 0.72) return false;
    if (std_v >= 3.5) return false;
    return median_laplacian_abs(gray.view()) <= 2.5;
}

bool is_coastal_beach_scene(const ImageView& frame_bgr) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const Image small = downsample_work(frame_bgr);
    const Image hsv = bgr_to_hsv(small.view());
    const Image valid = build_hud_valid_mask_small(kWorkW, kWorkH, false);
    int total = 0, sand = 0, deep_blue = 0, foam = 0;
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = valid.row(y);
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0) continue;
            ++total;
            const int b = br[x * 3 + 0], g = br[x * 3 + 1], r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0], s = hr[x * 3 + 1], v = hr[x * 3 + 2];
            if (h >= 12 && h <= 30 && s >= 28 && s <= 135 && v >= 130 && (r - b) >= 18) ++sand;
            if (h >= 95 && h <= 122 && s >= 165 && v >= 95 && (b - g) >= 18 && r <= b * 0.30) ++deep_blue;
            if (s <= 45 && v >= 205) ++foam;
        }
    }
    if (total == 0) return false;
    const double sr = static_cast<double>(sand) / total;
    const double dr = static_cast<double>(deep_blue) / total;
    const double fr = static_cast<double>(foam) / total;
    return (dr >= 0.14 && sr >= 0.12) || (dr >= 0.22 && fr >= 0.03);
}

RiverSegmentResult segment_river_water(const ImageView& frame_bgr, const Vec3f* temporal_ref_bgr) {
    RiverSegmentResult res{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return res;
    if (is_map_overlay_frame(frame_bgr)) {
        res.rejected_map_overlay = true;
        return res;
    }
    if (is_coastal_beach_scene(frame_bgr)) {
        res.rejected_coastal_beach = true;
        return res;
    }

    auto run_once = [&](const Image& small) -> RiverSegmentResult {
        RiverSegmentResult r{};
        const Image hsv = bgr_to_hsv(small.view());
        const Image gray = to_gray8(small.view());
        const Image valid = build_hud_valid_mask_small(kWorkW, kWorkH, false);
        const int total = std::max(1, count_nonzero(valid.view()));

        int snow_cnt = 0, grass_cnt = 0, autumn_cnt = 0;
        std::vector<double> snow_l;
        std::vector<double> cool_v;
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* vr = valid.row(y);
            const std::uint8_t* br = small.row(y);
            const std::uint8_t* hr = hsv.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0) continue;
                const int b = br[x * 3 + 0], g = br[x * 3 + 1], rv = br[x * 3 + 2];
                const int h = hr[x * 3 + 0], s = hr[x * 3 + 1], v = hr[x * 3 + 2];
                if (s <= 48 && v >= 165) {
                    ++snow_cnt;
                    double l = 0, a = 0, lb = 0;
                    bgr_to_lab_pixel(br[x * 3 + 0], br[x * 3 + 1], br[x * 3 + 2], l, a, lb);
                    snow_l.push_back(l);
                }
                if (h >= 34 && h <= 72 && s >= 65 && v >= 55 && g >= rv + 10) ++grass_cnt;
                if (h >= 8 && h <= 30 && s >= 75 && v >= 70 && rv >= b + 28) ++autumn_cnt;
                if (h >= 97 && h <= 122 && s >= 140 && v >= 28 && rv <= b * 0.30 && (b - g) >= 18) {
                    cool_v.push_back(v);
                }
            }
        }
        const double snow_r = static_cast<double>(snow_cnt) / total;
        const double grass_r = static_cast<double>(grass_cnt) / total;
        const double autumn_r = static_cast<double>(autumn_cnt) / total;
        const double snow_med_l = snow_l.empty() ? 85.0 : median(std::move(snow_l));
        const double cool_floor = cool_v.empty() ? 28.0 : std::max(28.0, std::min(95.0, median(std::move(cool_v)) * 0.62));

        Image m_cool(kWorkW, kWorkH, 1, 0);
        Image m_winter(kWorkW, kWorkH, 1, 0);
        Image m_day(kWorkW, kWorkH, 1, 0);
        Image m_autumn(kWorkW, kWorkH, 1, 0);

        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* vr = valid.row(y);
            const std::uint8_t* br = small.row(y);
            const std::uint8_t* hr = hsv.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (vr[x] == 0) continue;
                const int b = br[x * 3 + 0], g = br[x * 3 + 1], rv = br[x * 3 + 2];
                const int h = hr[x * 3 + 0], s = hr[x * 3 + 1], v = hr[x * 3 + 2];
                const double rb = static_cast<double>(rv) / std::max(b, 1);
                const double rg = static_cast<double>(rv) / std::max(g, 1);
                const double bg_ratio = static_cast<double>(b) / std::max(g, 1);
                // ① 冷色/夜间
                if (h >= 97 && h <= 122 && s >= 140 && v >= cool_floor && rb <= 0.30 && (b - g) >= 18) {
                    m_cool.row(y)[x] = 255;
                }
                // ② 冬季雪地河
                if (snow_r >= 0.24 && h >= 38 && h <= 96 && s >= 55 && s <= 185 && v >= 38 && v <= 195 &&
                    (g - rv) >= 14 && (g - b) >= -12 && rg <= 0.80) {
                    double l = 0, a = 0, lb = 0;
                    bgr_to_lab_pixel(br[x * 3 + 0], br[x * 3 + 1], br[x * 3 + 2], l, a, lb);
                    if (a <= -9.5 && l <= snow_med_l - 22.0) {
                        m_winter.row(y)[x] = 255;
                    }
                }
                // ③ 春夏河
                if (grass_r >= 0.04 && h >= 54 && h <= 92 && s >= 72 && s <= 170 && v >= 70 && v <= 220 &&
                    (g - rv) >= 28 && (b - rv) >= -14 && bg_ratio >= 0.44) {
                    m_day.row(y)[x] = 255;
                }
                // ④ 秋季河
                if (autumn_r >= 0.22 && h >= 52 && h <= 96 && s >= 65 && s <= 185 && v >= 45 && v <= 205 &&
                    (g - rv) >= 22) {
                    double l = 0, a = 0, lb = 0;
                    bgr_to_lab_pixel(br[x * 3 + 0], br[x * 3 + 1], br[x * 3 + 2], l, a, lb);
                    if (a <= -12.0) {
                        m_autumn.row(y)[x] = 255;
                    }
                }
            }
        }

        auto reject_pine = [&](const ImageView& raw, int min_a) {
            Image cleaned = clean_water_mask(raw, 5, min_a, 25, 16000);
            return filter_components_custom(cleaned.view(), [&](const ComponentStat& st, const std::vector<int>& pts) {
                if (st.area < area_from_720(min_a)) return false;
                Image cm(kWorkW, kWorkH, 1, 0);
                for (int idx : pts) cm.row(idx / kWorkW)[idx % kWorkW] = 255;
                // 剔除高纹理松树林误报。
                return median_laplacian_abs(gray.view(), cm.view()) < 7.5;
            });
        };

        m_cool = clean_water_mask(m_cool.view(), 5, 3200, 25, 16000);
        m_winter = reject_pine(m_winter.view(), 4000);
        m_day = reject_pine(m_day.view(), 3200);
        m_autumn = reject_pine(m_autumn.view(), 3200);

        struct Cand { RiverSeasonMode m; Image img; int cnt; };
        Cand cands[] = {
            {RiverSeasonMode::WinterSnow, std::move(m_winter), 0},
            {RiverSeasonMode::SpringSummerTeal, std::move(m_day), 0},
            {RiverSeasonMode::AutumnTeal, std::move(m_autumn), 0},
            {RiverSeasonMode::CoolNight, std::move(m_cool), 0},
        };
        int best_i = -1;
        int best_cnt = 0;
        for (int i = 0; i < 4; ++i) {
            cands[i].cnt = count_nonzero(cands[i].img.view());
            if (cands[i].cnt > best_cnt) {
                best_cnt = cands[i].cnt;
                best_i = i;
            }
        }
        if (best_i >= 0 && best_cnt >= area_from_720(3200)) {
            r.mode = cands[best_i].m;
            r.mask_small = std::move(cands[best_i].img);
            r.river_area_720 = static_cast<int>(std::lround(best_cnt * kAreaTo720));
            r.river_ratio = static_cast<double>(best_cnt) / total;
            double dummy_rb = 0.0;
            compute_mask_color_stats(small.view(), hsv.view(), r.mask_small.view(),
                                     r.med_v, dummy_rb, &r.med_h);
        } else {
            r.mask_small = Image(kWorkW, kWorkH, 1, 0);
        }
        return r;
    };

    const Image small = downsample_work(frame_bgr);
    res = run_once(small);

    // 色温自适应兜底：原始水占比 < 2.5% 且色偏显著时做 Von Kries 归一化重跑。
    if (res.river_ratio < 0.025) {
        const IlluminantEstimate est = estimate_scene_illuminant(small.view());
        if (est.cast_strength >= 0.14 || temporal_ref_bgr != nullptr) {
            bool applied = false;
            const Image wb = normalize_illuminant_bgr(small.view(), &applied, &est, temporal_ref_bgr, {}, 2.8, 0.14);
            if (applied) {
                auto wb_res = run_once(wb);
                if (wb_res.river_ratio >= 0.025 && wb_res.river_ratio > res.river_ratio * 1.5) {
                    wb_res.mode = RiverSeasonMode::WhiteBalanced;
                    res = std::move(wb_res);
                }
            }
        }
    }
    return res;
}

Image segment_bazaar_canal(const ImageView& frame_bgr,
                           double* out_ratio,
                           double* out_med_h,
                           double* out_med_s,
                           double* out_med_r) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return {};
    const Image small = downsample_work(frame_bgr);
    const Image hsv = bgr_to_hsv(small.view());
    const Image valid = build_hud_valid_mask_small(kWorkW, kWorkH, /*bazaar_layout=*/true);
    const int min_y = static_cast<int>(std::lround(72.0 / 4.0));

    Image raw(kWorkW, kWorkH, 1, 0);
    for (int y = min_y; y < kWorkH; ++y) {
        const std::uint8_t* vr = valid.row(y);
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        std::uint8_t* dr = raw.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if (vr[x] == 0) continue;
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            if (h >= 92 && h <= 110 && s >= 190 && r <= 22 && v >= 48) {
                dr[x] = 255;
            }
        }
    }
    Image mask = clean_water_mask(raw.view(), 7, 5500, 21, 22000);
    const int total_valid = std::max(1, count_nonzero(valid.view()));
    const int cnt = count_nonzero(mask.view());
    if (out_ratio) *out_ratio = static_cast<double>(cnt) / total_valid;
    if (cnt > 0 && (out_med_h || out_med_s || out_med_r)) {
        std::vector<double> hs, ss, rs;
        for (int y = 0; y < kWorkH; ++y) {
            const std::uint8_t* mr = mask.row(y);
            const std::uint8_t* br = small.row(y);
            const std::uint8_t* hr = hsv.row(y);
            for (int x = 0; x < kWorkW; ++x) {
                if (mr[x] == 0) continue;
                hs.push_back(hr[x * 3 + 0]);
                ss.push_back(hr[x * 3 + 1]);
                rs.push_back(br[x * 3 + 2]);
            }
        }
        if (out_med_h) *out_med_h = median(std::move(hs));
        if (out_med_s) *out_med_s = median(std::move(ss));
        if (out_med_r) *out_med_r = median(std::move(rs));
    }
    return mask;
}

bool is_bazaar_canal_water(const ImageView& frame_bgr) {
    double ratio = 0.0, mh = 0.0, ms = 0.0, mr = 255.0;
    (void)segment_bazaar_canal(frame_bgr, &ratio, &mh, &ms, &mr);
    return ratio >= 0.12 && mh >= 99.5 && ms >= 230.0 && mr < 10.0;
}

Image segment_bazaar_bridge(const ImageView& frame_bgr) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return {};
    const Image small = downsample_work(frame_bgr);
    const Image hsv = bgr_to_hsv(small.view());
    const int min_y = static_cast<int>(std::lround(85.0 / 4.0));
    Image raw(kWorkW, kWorkH, 1, 0);
    for (int y = min_y; y < kWorkH; ++y) {
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            const int r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const int v = hr[x * 3 + 2];
            if (h >= 112 && h <= 123 && s >= 68 && s <= 208 && v >= 142 && r >= 48) {
                raw.row(y)[x] = 255;
            }
        }
    }
    return filter_components_custom(raw.view(), [](const ComponentStat& st, const std::vector<int>&) {
        const int cy_720 = (st.y + st.h / 2) * 4;
        const int min_a = (cy_720 >= 470) ? area_from_720(15000) : area_from_720(6000);
        return st.area >= min_a;
    });
}

double bazaar_cast_ellipse_ratio(double x_720, double y_720) {
    const double dx = (x_720 - 640.0) / 345.0;
    const double dy = (y_720 - 445.0) / 248.0;
    return std::hypot(dx, dy);
}

OceanSide detect_ocean_side(const ImageView& mask_small) {
    if (mask_small.empty() || mask_small.channels() != 1) return OceanSide::None;
    const int w = mask_small.width();
    const int h = mask_small.height();
    const int y0 = static_cast<int>(std::lround(h * (110.0 / 720.0)));
    const int y1 = static_cast<int>(std::lround(h * (600.0 / 720.0)));
    const int mid = w / 2;
    const int half_area = std::max(1, mid * std::max(1, y1 - y0));
    const int left_cnt = count_nonzero(mask_small, {0, y0, mid, y1 - y0});
    const int right_cnt = count_nonzero(mask_small, {mid, y0, w - mid, y1 - y0});
    // 左右半区的 HUD 遮挡量不同：左下摇杆 + 左上任务条吃掉左半约 39% 面积，
    // 右半只有约 8%。同一片海在左侧时像素计数天然偏少，实测要 1.87 倍面积
    // 才能判成 Left，于是海在左时经常被误判为 Right，接着就往内陆转。
    // 这里用 1.35 的保守补偿缩小偏差（不取全量 1.87，避免对称海湾反复抖动）。
    constexpr double kLeftHudCompensation = 1.35;
    const double lr = static_cast<double>(left_cnt) * kLeftHudCompensation / half_area;
    const double rr = static_cast<double>(right_cnt) / half_area;
    if (std::max(lr, rr) < 0.04) return OceanSide::None;
    return (lr >= rr) ? OceanSide::Left : OceanSide::Right;
}

namespace {

// 提取单行内属于当前巡逻海侧 (ocean_side) 的陆海交界点（归一化到 1280 宽基准）：
// 先合并 < bridge_px 的碎浪空隙得到连续海面区段，再以画面中心列 center_x 为参考，
// 屏蔽半岛/岬角对岸绕过来的海面防止镜头抖动，同时保留 90° 内凹深水墙的转向信号。
std::optional<double> row_shoreline_edge_720(const std::uint8_t* row, int w, OceanSide ocean_side) {
    if (row == nullptr || w <= 0 || ocean_side == OceanSide::None) {
        return std::nullopt;
    }
    const double scale = static_cast<double>(w) / 1280.0;
    const int bridge_px = std::max(1, static_cast<int>(std::lround(48.0 * scale)));
    const int min_run_px = std::max(1, static_cast<int>(std::lround(25.0 * scale)));
    const int sep_px = std::max(1, static_cast<int>(std::lround(100.0 * scale)));
    const int edge_margin = std::max(1, static_cast<int>(std::lround(120.0 * scale)));
    const int center_x = w / 2;

    std::vector<int> xs;
    xs.reserve(static_cast<std::size_t>(w));
    for (int x = 0; x < w; ++x) {
        if (row[x] != 0) {
            xs.push_back(x);
        }
    }
    if (static_cast<int>(xs.size()) < min_run_px) {
        return std::nullopt;
    }

    std::vector<std::pair<int, int>> runs;
    int r0 = xs.front();
    int prev = xs.front();
    for (std::size_t i = 1; i < xs.size(); ++i) {
        if (xs[i] - prev >= bridge_px) {
            if ((prev - r0 + 1) >= min_run_px) {
                runs.emplace_back(r0, prev);
            }
            r0 = xs[i];
        }
        prev = xs[i];
    }
    if ((prev - r0 + 1) >= min_run_px) {
        runs.emplace_back(r0, prev);
    }
    if (runs.empty()) {
        return std::nullopt;
    }

    const double to_720 = 1280.0 / static_cast<double>(w);
    if (ocean_side == OceanSide::Right) {
        for (std::size_t idx = 0; idx < runs.size(); ++idx) {
            const auto [a, b] = runs[idx];
            if (a <= center_x && center_x <= b) {
                if (idx + 1 < runs.size() && (runs[idx + 1].first - b) >= sep_px && a <= edge_margin) {
                    return static_cast<double>(runs[idx + 1].first) * to_720;
                }
                return static_cast<double>(a) * to_720;
            }
        }
        for (const auto& [a, b] : runs) {
            (void)b;
            if (a > center_x) {
                return static_cast<double>(a) * to_720;
            }
        }
        return std::nullopt;
    }

    for (std::size_t idx = 0; idx < runs.size(); ++idx) {
        const auto [a, b] = runs[idx];
        if (a <= center_x && center_x <= b) {
            if (idx > 0 && (a - runs[idx - 1].second) >= sep_px && b >= (w - edge_margin)) {
                return static_cast<double>(runs[idx - 1].second) * to_720;
            }
            return static_cast<double>(b) * to_720;
        }
    }
    for (auto it = runs.rbegin(); it != runs.rend(); ++it) {
        if (it->second < center_x) {
            return static_cast<double>(it->second) * to_720;
        }
    }
    return std::nullopt;
}

} // namespace

double ahead_horizon_ocean_ratio(const ImageView& mask_small) {
    if (mask_small.empty() || mask_small.channels() != 1) return 0.0;
    const int w = mask_small.width();
    const int h = mask_small.height();
    const int y1 = static_cast<int>(std::lround(h * 0.30));
    const int x0 = static_cast<int>(std::lround(w * 0.12));
    const int x1 = static_cast<int>(std::lround(w * 0.88));
    if (y1 <= 0 || x1 <= x0) return 0.0;
    const Rect r{x0, 0, x1 - x0, y1};
    return static_cast<double>(count_nonzero(mask_small, r)) / static_cast<double>(std::max(1, r.area()));
}

CoastlineAnalysis analyze_coastline(const ImageView& mask_small,
                                    OceanSide active_side,
                                    double desired_offset_px_720) {
    CoastlineAnalysis out{};
    if (mask_small.empty() || mask_small.channels() != 1) return out;
    const int w = mask_small.width();
    const int h = mask_small.height();
    out.side = (active_side == OceanSide::None) ? detect_ocean_side(mask_small) : active_side;
    out.ocean_ratio = static_cast<double>(count_nonzero(mask_small)) / std::max(1, w * h);

    // 正前方脚前走廊 (540..740, 230..410)、前方海面 (480..800, 110..260)、脚下 (560..720, 390..510) 与顶部远海带。
    const Rect ahead_r{w * 540 / 1280, h * 230 / 720, std::max(1, w * 200 / 1280), std::max(1, h * 180 / 720)};
    const Rect front_r{w * 480 / 1280, h * 110 / 720, std::max(1, w * 320 / 1280), std::max(1, h * 150 / 720)};
    const Rect feet_r{w * 560 / 1280, h * 390 / 720, std::max(1, w * 160 / 1280), std::max(1, h * 120 / 720)};
    out.ahead_water_ratio = static_cast<double>(count_nonzero(mask_small, ahead_r)) / ahead_r.area();
    out.ahead_corridor_water_ratio = out.ahead_water_ratio;
    out.front_ocean_ratio = static_cast<double>(count_nonzero(mask_small, front_r)) / front_r.area();
    out.feet_water_ratio = static_cast<double>(count_nonzero(mask_small, feet_r)) / feet_r.area();
    out.horizon_ocean_ratio = ahead_horizon_ocean_ratio(mask_small);
    if (out.side == OceanSide::None) return out;

    std::vector<double> ahead_xs, side_xs;
    for (int y720 = 140; y720 <= 500; y720 += 10) {
        const int y = std::clamp(y720 * h / 720, 0, h - 1);
        const auto edge_x720 = row_shoreline_edge_720(mask_small.row(y), w, out.side);
        if (!edge_x720.has_value()) continue;
        if (y720 <= 330) ahead_xs.push_back(*edge_x720);
        if (y720 >= 360) side_xs.push_back(*edge_x720);
    }

    if (ahead_xs.size() >= 3) {
        out.ahead_edge_x_720 = median(ahead_xs);
        out.has_ahead_coast = (ahead_xs.size() >= 4);
    }
    if (!side_xs.empty()) {
        out.side_edge_x_720 = median(side_xs);
    }
    const double sign = (out.side == OceanSide::Left) ? 1.0 : -1.0;
    const double target_edge = 640.0 - sign * desired_offset_px_720;
    if (out.ahead_edge_x_720.has_value() && out.side_edge_x_720.has_value()) {
        out.inward_bend_px = (*out.ahead_edge_x_720 - *out.side_edge_x_720) * sign;
        out.steer_err_x_720 = (0.72 * *out.ahead_edge_x_720 + 0.28 * *out.side_edge_x_720) - target_edge;
    } else if (out.ahead_edge_x_720.has_value()) {
        out.steer_err_x_720 = *out.ahead_edge_x_720 - target_edge;
    } else if (out.side_edge_x_720.has_value()) {
        out.steer_err_x_720 = *out.side_edge_x_720 - target_edge;
    }
    return out;
}

BridgeGlideDecision evaluate_bridge_glide(const CoastlineAnalysis& cur,
                                          std::optional<double> prev_ahead_edge_x_720,
                                          double ahead_water_abort,
                                          double jump_threshold_px) {
    BridgeGlideDecision dec{};
    if (cur.ahead_water_ratio > ahead_water_abort) {
        dec.abort_water_ahead = true;
        return dec;
    }
    dec.coast_lost = (cur.ocean_ratio < 0.03) || !cur.steer_err_x_720.has_value();
    if (prev_ahead_edge_x_720.has_value() && cur.ahead_edge_x_720.has_value()) {
        const double delta = *cur.ahead_edge_x_720 - *prev_ahead_edge_x_720;
        const bool toward_inland = (cur.side == OceanSide::Left) ? (delta < -jump_threshold_px)
                                                                 : (delta > jump_threshold_px);
        dec.inland_jump = toward_inland;
    }
    dec.should_glide = dec.coast_lost || dec.inland_jump;
    return dec;
}

double coastal_scene_motion(const ImageView& prev_bgr, const ImageView& cur_bgr, OceanSide ocean_side) {
    if (prev_bgr.empty() || cur_bgr.empty() || prev_bgr.channels() < 3 || cur_bgr.channels() < 3) {
        return 0.0;
    }
    const Image sp = downsample_work(prev_bgr);
    const Image sc = downsample_work(cur_bgr);
    const Image hsv = bgr_to_hsv(sc.view());
    const Image gp = to_gray8(sp.view());
    const Image gc = to_gray8(sc.view());

    const int y0 = kWorkH * 130 / 720;
    const int y1 = kWorkH * 580 / 720;
    const int x0 = (ocean_side == OceanSide::Left) ? (kWorkW * 700 / 1280) : (kWorkW * 100 / 1280);
    const int x1 = (ocean_side == OceanSide::Left) ? (kWorkW * 1180 / 1280) : (kWorkW * 580 / 1280);

    double sum = 0.0;
    int cnt = 0;
    // 屏蔽手机端左下虚拟摇杆 (65,130,r=39)、左侧任务栏 (x<105,y<88) 与右侧动作按钮 (x>=260,y>=76)，
    // 防止推杆动画或任务图标抖动把帧差抬过阈值、掩盖顶墙卡死。
    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* hr = hsv.row(y);
        const std::uint8_t* rp = gp.row(y);
        const std::uint8_t* rc = gc.row(y);
        const int dy_j = y - 130;
        for (int x = x0; x < x1; ++x) {
            if ((x < 105 && y < 88) || (x >= 260 && y >= 76)) continue;
            const int dx_j = x - 65;
            if (dx_j * dx_j + dy_j * dy_j <= 39 * 39) continue;
            const int h = hr[x * 3 + 0];
            const int s = hr[x * 3 + 1];
            const bool low_sat_solid = (s <= 105);
            const bool green_grass = (h >= 34 && h <= 78 && s >= 55);
            if (!low_sat_solid && !green_grass) continue;
            sum += std::abs(static_cast<int>(rp[x]) - static_cast<int>(rc[x]));
            ++cnt;
        }
    }
    return (cnt >= 32) ? (sum / cnt) : mean_absdiff_gray(gp.subview({x0, y0, x1 - x0, y1 - y0}),
                                                         gc.subview({x0, y0, x1 - x0, y1 - y0}));
}

double beacon_scene_motion(const ImageView& prev_bgr, const ImageView& cur_bgr) {
    if (prev_bgr.empty() || cur_bgr.empty() || prev_bgr.channels() < 3 || cur_bgr.channels() < 3) {
        return 0.0;
    }
    const Image sp = downsample_work(prev_bgr);
    const Image sc = downsample_work(cur_bgr);
    const Image hsv = bgr_to_hsv(sc.view());
    const Image gp = to_gray8(sp.view());
    const Image gc = to_gray8(sc.view());
    Image mask(kWorkW, kWorkH, 1, 0);
    for (int y = kWorkH * 140 / 720; y < kWorkH * 580 / 720; ++y) {
        const std::uint8_t* hr = hsv.row(y);
        std::uint8_t* mr = mask.row(y);
        for (int x = kWorkW * 80 / 1280; x < kWorkW * 1200 / 1280; ++x) {
            // 排除屏幕中央角色躯干与高饱和海面。
            if (x >= kWorkW * 520 / 1280 && x <= kWorkW * 760 / 1280) continue;
            const int h = hr[x * 3 + 0], s = hr[x * 3 + 1], v = hr[x * 3 + 2];
            if (h >= 94 && h <= 114 && s >= 145 && v >= 95) continue;
            mr[x] = 255;
        }
    }
    return mean_absdiff_gray(gp.view(), gc.view(), mask.view());
}

bool has_ahead_boulder_wall(const ImageView& frame_bgr, const ImageView& mask_small) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const Image small = downsample_work(frame_bgr);
    const Image hsv = bgr_to_hsv(small.view());
    const int y0 = static_cast<int>(kWorkH * 0.30);
    const int y1 = static_cast<int>(kWorkH * 0.54);
    const int x0 = static_cast<int>(kWorkW * 0.36);
    const int x1 = static_cast<int>(kWorkW * 0.64);
    int total = 0, blocked = 0;
    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* hr = hsv.row(y);
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* mr = (!mask_small.empty() && mask_small.width() == kWorkW &&
                                  mask_small.height() == kWorkH)
                                     ? mask_small.row(y)
                                     : nullptr;
        for (int x = x0; x < x1; ++x) {
            ++total;
            if (mr && mr[x] != 0) continue;
            const int b = br[x * 3 + 0], g = br[x * 3 + 1], r = br[x * 3 + 2];
            const int h = hr[x * 3 + 0], s = hr[x * 3 + 1], v = hr[x * 3 + 2];
            const bool walkable_sand = (h >= 12 && h <= 32 && s >= 24 && s <= 135 && v >= 130 && (r - b) >= 14);
            const bool walkable_snow = (s <= 45 && v >= 175);
            const bool walkable_grass = (h >= 34 && h <= 76 && s >= 55 && v >= 85);
            // 南侧退潮赶海浅滩为可涉水亮青绿/青蓝浅海（实测夜间 H=82..108, S>=120, V>=110），绝不可误判为巨石墙。
            const bool walkable_tidal_shallow =
                (h >= 70 && h <= 112 && s >= 65 && v >= 65 && (g - r) >= 24 && (b - r) >= 18);
            if (!walkable_sand && !walkable_snow && !walkable_grass && !walkable_tidal_shallow) {
                ++blocked;
            }
        }
    }
    return total > 0 && (static_cast<double>(blocked) / total >= 0.62);
}

Close3DBoulderHit detect_close_3d_boulder_block(const ImageView& frame_bgr,
                                                const ImageView& ocean_mask_small,
                                                const ImageView& pier_mask_small) {
    Close3DBoulderHit out{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return out;
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    if (fw < 160 || fh < 90) return out;

    // 720p 对称角色居中近前走廊：x=240..1040 (宽 800, 中心 640), y=60..390 (高 330)，4x 降采样为 200x82 极速分析。
    constexpr int kSubW = 200;
    constexpr int kSubH = 82;
    const int rx0 = fw * 240 / 1280;
    const int ry0 = fh * 60 / 720;
    const int rw = std::max(16, fw * 800 / 1280);
    const int rh = std::max(16, fh * 330 / 720);
    const Rect roi = Rect{rx0, ry0, rw, rh}.clamped(fw, fh);
    if (roi.w < 16 || roi.h < 16) return out;

    const Image crop = resize(to_bgr24(frame_bgr.subview(roi)).view(), kSubW, kSubH, InterpMode::Area);
    Image gray(kSubW, kSubH, 1, 0);
    Image raw_rock(kSubW, kSubH, 1, 0);
    Image warm_rock_cand(kSubW, kSubH, 1, 0);
    Image walkable_base(kSubW, kSubH, 1, 0);
    Image cool_sand_cand(kSubW, kSubH, 1, 0);
    std::array<std::uint8_t, kSubW * kSubH> v_grid{};
    std::array<std::uint8_t, kSubW * kSubH> s_grid{};

    const bool has_ocean = (!ocean_mask_small.empty() && ocean_mask_small.channels() == 1);
    const bool has_pier = (!pier_mask_small.empty() && pier_mask_small.channels() == 1);

    for (int y = 0; y < kSubH; ++y) {
        const std::uint8_t* prow = crop.row(y);
        std::uint8_t* grow = gray.row(y);
        std::uint8_t* rrow = raw_rock.row(y);
        std::uint8_t* wrmrow = warm_rock_cand.row(y);
        std::uint8_t* wrow = walkable_base.row(y);
        std::uint8_t* crow = cool_sand_cand.row(y);
        const int oy = has_ocean ? std::clamp((ry0 + (y * rh) / kSubH) * ocean_mask_small.height() / fh,
                                              0, ocean_mask_small.height() - 1)
                                 : 0;
        const int py = has_pier ? std::clamp((ry0 + (y * rh) / kSubH) * pier_mask_small.height() / fh,
                                             0, pier_mask_small.height() - 1)
                                : 0;
        const std::uint8_t* orow = has_ocean ? ocean_mask_small.row(oy) : nullptr;
        const std::uint8_t* pirow = has_pier ? pier_mask_small.row(py) : nullptr;

        for (int x = 0; x < kSubW; ++x) {
            const int b = prow[x * 3 + 0];
            const int g = prow[x * 3 + 1];
            const int r = prow[x * 3 + 2];
            grow[x] = static_cast<std::uint8_t>(std::clamp((114 * b + 587 * g + 299 * r) / 1000, 0, 255));

            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(static_cast<std::uint8_t>(b),
                             static_cast<std::uint8_t>(g),
                             static_cast<std::uint8_t>(r), h, sat, v);
            v_grid[static_cast<std::size_t>(y * kSubW + x)] = v;
            s_grid[static_cast<std::size_t>(y * kSubW + x)] = sat;

            const int fx = rx0 + (x * rw) / kSubW;
            bool is_water_or_pier = false;
            if (orow != nullptr) {
                const int ox = std::clamp(fx * ocean_mask_small.width() / fw, 0, ocean_mask_small.width() - 1);
                if (orow[ox] != 0) is_water_or_pier = true;
            }
            if (pirow != nullptr) {
                const int px = std::clamp(fx * pier_mask_small.width() / fw, 0, pier_mask_small.width() - 1);
                if (pirow[px] != 0) is_water_or_pier = true;
            }

            // 同步以青绿浅海/蓝青深海、暮色青绿碎浪带及近岸白浪泡沫判不可通行水体，
            // 严防白浪带与暮色近岸浅水既被误计入 walkable 又被 neutral_rock 吞成 48k 假巨石！
            // 夜间石板蓝灰真礁石实测 H∈[105,110], S∈[130,152], B-R∈[40,68], G-R∈[16,32] (B>>G)，
            // 与青绿浅水 (H∈[72,98], G≈B>>R) 及深蓝海存在清晰色度间隔，绝不切空夜间真礁。
            const bool dusk_cyan_shallow_water =
                (h >= 72 && h <= 98 && sat >= 38 && v >= 48 && v <= 165 &&
                 (g - r) >= 12 && (b - r) >= 10 && g >= b - 8);
            const bool hsv_water =
                dusk_cyan_shallow_water ||
                (h >= 70 && h <= 98 && sat >= 105 && v >= 48 && (g - r) >= 36) ||
                (h > 98 && h <= 130 && v >= 48 &&
                 ((sat >= 162 && (b - r) >= 65) ||
                  (sat >= 132 && (b - r) >= 78 && (g - r) >= 42)));
            const bool surf_foam = (sat <= 52 && v >= 180 && b >= r - 6);
            if (is_water_or_pier || hsv_water || surf_foam) {
                continue;
            }

            // 立体海岸礁石/岩崖色域：同时覆盖中性灰岩、深色岩缝暗影 (V>=18) 与夜间/海边环境光冷蓝灰礁石
            // （实测夜间端点 A 蓝灰礁石 H∈[105,110], S∈[115,152], V∈[70,160], B-R∈[40,72], G-R∈[16,34]），
            // 严格排暖色沙滩 (R>B+10)、青蓝深海 (G-R>38)、绿草 (H∈[34,70]) 与纯白干雪 (V>192, S<30)。
            const bool neutral_rock =
                (sat <= 72 && v >= 18 && v <= 186 && std::abs(r - b) <= 36 && (r - b) <= 22 && (g - r) <= 20);
            const bool slate_blue_rock =
                (h >= 96 && h <= 142 && sat >= 24 && sat <= 156 && v >= 18 && v <= 192 &&
                 (b - r) >= 8 && (b - r) <= 78 && (g - r) <= 38);
            if (neutral_rock || slate_blue_rock) {
                rrow[x] = 255;
                // 夜间平坦冷蓝灰沙滩候选色域（实拍 R7/R6 夜间开阔平滩 S∈[35,54], B-R∈[9,23], V∈[56,118]）：
                // 下界 S>=26 避开纯中性灰岩崖，上界 S<=74 & B-R<=34 避开 R6 高饱和蓝灰真礁石 (S≈112, B-R≈56)；
                // 仅作后续局部低梯度平坦验证的候选集合，绝不单凭颜色剔除黄昏/夜间真岩壁。
                if (v >= 35 && v <= 148 && sat >= 26 && sat <= 74 && h >= 94 && h <= 145 &&
                    (b - r) >= 5 && (b - r) <= 34) {
                    crow[x] = 255;
                }
            } else {
                // 海岸礁石尽头旁侧常紧邻陡峭绿草岩坡（如海岸两端草崖），不可当作平坦干沙滩绕行走廊；
                // 同时覆盖白天暖黄沙滩 (H∈[8,34]) 与暮色暖粉红沙滩（H 跨红轴 ∈[0,7]∪[145,179], R>=B+16, R>=G+8），
                // 防止暮色开阔沙滩被误判为 lw=0%/rw=0% 无绕行走廊。
                const bool walkable_dusk_pink_sand =
                    ((h <= 7 || h >= 145) && sat >= 35 && v >= 58 && (r - b) >= 16 && (r - g) >= 8);
                const bool walkable_sand =
                    (h >= 8 && h <= 34 && r >= b + 8 && v >= 65) || walkable_dusk_pink_sand;
                const bool walkable_dry = (sat < 42 && v > 186 && r >= b - 8);
                if (walkable_sand || walkable_dry) {
                    wrow[x] = 255;
                }
                // 晴天暖棕 3D 巨石受光岩面候选（实测 R18 t0192s / R17 t0087s 端点 A 巨石
                // H∈[15,32], S∈[35,106], V∈[65,212], R-B∈[22,80]，而同帧平坦暖橙干沙滩 H≈11, S≈133..153, R-B≈86..130）：
                // 绝不单凭颜色直判，须经下方「与真实暗灰岩缝种子 8-连通贴合 + 自身具备 3D 棱面梯度」双重门控才移入 raw_rock。
                const bool warm_brown_rock =
                    (h >= 15 && h <= 32 && sat >= 35 && sat <= 106 && v >= 65 && v <= 212 &&
                     (r - b) >= 22 && (r - b) <= 80 && r >= g - 4 && g >= b + 4);
                if (warm_brown_rock) {
                    wrmrow[x] = 255;
                }
            }
        }
    }

    // 3x3 对称 Sobel 局部灰度梯度幅值（/4 归一化），L/R 镜像严格不变，用于分离光滑夜滩与带陡峭棱面的 3D 礁石。
    std::array<float, kSubW * kSubH> gmag{};
    for (int y = 1; y < kSubH - 1; ++y) {
        const std::uint8_t* r0 = gray.row(y - 1);
        const std::uint8_t* r1 = gray.row(y);
        const std::uint8_t* r2 = gray.row(y + 1);
        for (int x = 1; x < kSubW - 1; ++x) {
            const int gx = -static_cast<int>(r0[x - 1]) + static_cast<int>(r0[x + 1]) -
                           2 * static_cast<int>(r1[x - 1]) + 2 * static_cast<int>(r1[x + 1]) -
                           static_cast<int>(r2[x - 1]) + static_cast<int>(r2[x + 1]);
            const int gy = -static_cast<int>(r0[x - 1]) - 2 * static_cast<int>(r0[x]) -
                           static_cast<int>(r0[x + 1]) + static_cast<int>(r2[x - 1]) +
                           2 * static_cast<int>(r2[x]) + static_cast<int>(r2[x + 1]);
            gmag[static_cast<std::size_t>(y * kSubW + x)] =
                static_cast<float>(std::hypot(static_cast<double>(gx) * 0.25, static_cast<double>(gy) * 0.25));
        }
    }

    // 晴天暖棕 3D 岩面双重门控合并（L/R 严格对称）：
    // 1) 从既有中性灰/暗岩缝核心（raw_rock 且非冷夜滩候选）筛选足够面积的真实岩缝锚点（>=24px）；
    // 2) 对 warm_rock_cand 逐 8-连通块校验：必须紧贴暗灰岩缝锚点（接触 >=14 像素）且块内部具备
    //    真实 3D 岩石棱面梯度（p75>=3.8 && g>=6 占 >=14%，严格排除低梯度平坦干沙滩与偶发阴影沙带）；
    // 3) 仅将通过双重门控的暖棕岩面移入 raw_rock 并同步从 walkable_base 剔除。
    {
        std::vector<std::uint8_t> anchor_seed(static_cast<std::size_t>(kSubW * kSubH), 0);
        std::vector<std::uint8_t> seed_vis(static_cast<std::size_t>(kSubW * kSubH), 0);
        std::vector<int> q;
        q.reserve(1024);
        for (int y = 0; y < kSubH; ++y) {
            const std::uint8_t* rrow = raw_rock.row(y);
            const std::uint8_t* crow = cool_sand_cand.row(y);
            for (int x = 0; x < kSubW; ++x) {
                const int idx = y * kSubW + x;
                if (rrow[x] == 0 || crow[x] != 0 || seed_vis[static_cast<std::size_t>(idx)] != 0) continue;
                q.clear();
                q.push_back(idx);
                seed_vis[static_cast<std::size_t>(idx)] = 1;
                int dark_seed_cnt = 0;
                for (std::size_t hi = 0; hi < q.size(); ++hi) {
                    const int cur = q[hi];
                    if (v_grid[static_cast<std::size_t>(cur)] <= 135) {
                        ++dark_seed_cnt;
                    }
                    const int cx = cur % kSubW;
                    const int cy = cur / kSubW;
                    for (int dy = -1; dy <= 1; ++dy) {
                        const int ny = cy + dy;
                        if (ny < 0 || ny >= kSubH) continue;
                        const std::uint8_t* nr = raw_rock.row(ny);
                        const std::uint8_t* nc = cool_sand_cand.row(ny);
                        for (int dx = -1; dx <= 1; ++dx) {
                            if (dx == 0 && dy == 0) continue;
                            const int nx = cx + dx;
                            if (nx < 0 || nx >= kSubW) continue;
                            const int ni = ny * kSubW + nx;
                            if (seed_vis[static_cast<std::size_t>(ni)] != 0 || nr[nx] == 0 || nc[nx] != 0) continue;
                            seed_vis[static_cast<std::size_t>(ni)] = 1;
                            q.push_back(ni);
                        }
                    }
                }
                // 要求锚点块包含足够真实暗岩缝阴影（dark_seed_cnt>=16 且占 >=30%），彻底隔离明亮白浪边缘浅灰湿沙。
                if (static_cast<int>(q.size()) >= 24 && dark_seed_cnt >= 16 &&
                    dark_seed_cnt * 10 >= static_cast<int>(q.size()) * 3) {
                    for (int pi : q) {
                        anchor_seed[static_cast<std::size_t>(pi)] = 1;
                    }
                }
            }
        }

        std::vector<std::uint8_t> warm_vis(static_cast<std::size_t>(kSubW * kSubH), 0);
        std::vector<float> warm_grads;
        warm_grads.reserve(1024);
        for (int y = 0; y < kSubH; ++y) {
            const std::uint8_t* wrm = warm_rock_cand.row(y);
            for (int x = 0; x < kSubW; ++x) {
                const int start = y * kSubW + x;
                if (wrm[x] == 0 || warm_vis[static_cast<std::size_t>(start)] != 0) continue;
                q.clear();
                q.push_back(start);
                warm_vis[static_cast<std::size_t>(start)] = 1;
                int seed_contacts = 0;
                for (std::size_t hi = 0; hi < q.size(); ++hi) {
                    const int cur = q[hi];
                    const int cx = cur % kSubW;
                    const int cy = cur / kSubW;
                    bool touches_seed = false;
                    for (int dy = -1; dy <= 1; ++dy) {
                        const int ny = cy + dy;
                        if (ny < 0 || ny >= kSubH) continue;
                        const std::uint8_t* nw = warm_rock_cand.row(ny);
                        for (int dx = -1; dx <= 1; ++dx) {
                            if (dx == 0 && dy == 0) continue;
                            const int nx = cx + dx;
                            if (nx < 0 || nx >= kSubW) continue;
                            const int ni = ny * kSubW + nx;
                            if (anchor_seed[static_cast<std::size_t>(ni)] != 0) {
                                touches_seed = true;
                            }
                            if (warm_vis[static_cast<std::size_t>(ni)] == 0 && nw[nx] != 0) {
                                warm_vis[static_cast<std::size_t>(ni)] = 1;
                                q.push_back(ni);
                            }
                        }
                    }
                    if (touches_seed) ++seed_contacts;
                }
                if (seed_contacts < 14 || static_cast<int>(q.size()) < 40) continue;

                warm_grads.clear();
                int warm_g6 = 0;
                for (int pi : q) {
                    const int px = pi % kSubW;
                    const int py = pi / kSubW;
                    if (px <= 0 || px >= kSubW - 1 || py <= 0 || py >= kSubH - 1) continue;
                    // 仅采 warm_rock_cand 自身 3x3 严格内部像素梯度，彻底隔离散落小暗石/贝壳与平滑沙滩之间的边界跳变。
                    bool all_inside = true;
                    for (int dy = -1; dy <= 1 && all_inside; ++dy) {
                        const std::uint8_t* ww = warm_rock_cand.row(py + dy);
                        for (int dx = -1; dx <= 1; ++dx) {
                            if (ww[px + dx] == 0) {
                                all_inside = false;
                                break;
                            }
                        }
                    }
                    if (!all_inside) continue;
                    const float gv = gmag[static_cast<std::size_t>(pi)];
                    warm_grads.push_back(gv);
                    if (gv >= 6.0f) ++warm_g6;
                }
                if (warm_grads.size() < 20) continue;
                std::sort(warm_grads.begin(), warm_grads.end());
                const std::size_t wn = warm_grads.size();
                const float wp75 = warm_grads[std::min(
                    wn - 1, static_cast<std::size_t>(std::lround(0.75 * static_cast<double>(wn - 1))))];
                const double wg6_ratio = static_cast<double>(warm_g6) / static_cast<double>(wn);
                if (wp75 >= 3.8f && wg6_ratio >= 0.14) {
                    for (int pi : q) {
                        const int px = pi % kSubW;
                        const int py = pi / kSubW;
                        raw_rock.row(py)[px] = 255;
                        walkable_base.row(py)[px] = 0;
                    }
                }
            }
        }
    }

    // 仅取 raw_rock 3x3 严格内部像素参与局部粗糙度统计，杜绝水岸线/草坡外轮廓把平滑沙滩误拉成高梯度。
    Image raw_interior(kSubW, kSubH, 1, 0);
    for (int y = 1; y < kSubH - 1; ++y) {
        const std::uint8_t* s0 = raw_rock.row(y - 1);
        const std::uint8_t* s1 = raw_rock.row(y);
        const std::uint8_t* s2 = raw_rock.row(y + 1);
        std::uint8_t* irow = raw_interior.row(y);
        for (int x = 1; x < kSubW - 1; ++x) {
            if (s1[x] != 0 && s0[x - 1] != 0 && s0[x] != 0 && s0[x + 1] != 0 &&
                s1[x - 1] != 0 && s1[x + 1] != 0 &&
                s2[x - 1] != 0 && s2[x] != 0 && s2[x + 1] != 0) {
                irow[x] = 255;
            }
        }
    }

    Image rock_mask(kSubW, kSubH, 1, 0);
    std::array<int, 256> v_hist{};
    int total_rock = 0;
    int total_raw_rock = 0;
    int smooth_night_sand_px = 0;
    int dark_rock = 0;
    int center_rock_hits = 0;
    int center_total = 0;
    int left_walk_hits = 0;
    int left_total = 0;
    int right_walk_hits = 0;
    int right_total = 0;

    for (int y = 0; y < kSubH; ++y) {
        const std::uint8_t* rrow = raw_rock.row(y);
        const std::uint8_t* wrow = walkable_base.row(y);
        const std::uint8_t* crow = cool_sand_cand.row(y);
        std::uint8_t* mrow = rock_mask.row(y);
        const bool in_fwd_y = (y >= 25 && y < 78); // 720p y=160..372

        for (int x = 0; x < kSubW; ++x) {
            const bool in_left_lane = in_fwd_y && (x >= 50 && x < 100);   // 720p x=440..640
            const bool in_right_lane = in_fwd_y && (x >= 100 && x < 150); // 720p x=640..840
            const bool in_center_lane = in_fwd_y && (x >= 70 && x < 130); // 720p x=520..760
            if (in_left_lane) ++left_total;
            if (in_right_lane) ++right_total;
            if (in_center_lane) ++center_total;

            if (rrow[x] != 0) {
                ++total_raw_rock;
                bool is_smooth_night_sand = false;
                if (crow[x] != 0) {
                    // 7x7（对应 720p 28x28px）对称窗口内全为低梯度光滑夜滩（实测 R7 平滩均值 1.1..2.1，
                    // 真礁石 R6/R5 局部均值 4.2..5.5 且存在大量 >=6.5 棱面梯度），将其归还为可通行夜间平滩走廊。
                    double sum_g = 0.0;
                    float max_g = 0.0f;
                    int cnt = 0;
                    const int y0 = std::max(1, y - 3);
                    const int y1 = std::min(kSubH - 2, y + 3);
                    const int x0 = std::max(1, x - 3);
                    const int x1 = std::min(kSubW - 2, x + 3);
                    for (int yy = y0; yy <= y1; ++yy) {
                        const std::uint8_t* irow = raw_interior.row(yy);
                        const std::size_t row_off = static_cast<std::size_t>(yy * kSubW);
                        for (int xx = x0; xx <= x1; ++xx) {
                            if (irow[xx] != 0) {
                                const float gv = gmag[row_off + static_cast<std::size_t>(xx)];
                                sum_g += static_cast<double>(gv);
                                if (gv > max_g) max_g = gv;
                                ++cnt;
                            }
                        }
                    }
                    if (cnt >= 14 && (sum_g / static_cast<double>(cnt)) < 2.3 && max_g < 6.5f) {
                        is_smooth_night_sand = true;
                    }
                }
                if (is_smooth_night_sand) {
                    ++smooth_night_sand_px;
                    if (in_left_lane) ++left_walk_hits;
                    if (in_right_lane) ++right_walk_hits;
                } else {
                    mrow[x] = 255;
                    ++total_rock;
                    const std::uint8_t v = v_grid[static_cast<std::size_t>(y * kSubW + x)];
                    ++v_hist[v];
                    if (v <= 132) ++dark_rock;
                    if (in_center_lane) ++center_rock_hits;
                }
            } else if (wrow[x] != 0) {
                if (in_left_lane) ++left_walk_hits;
                if (in_right_lane) ++right_walk_hits;
            }
        }
    }

    if (center_total > 0 && left_total > 0 && right_total > 0) {
        out.left_walkable = static_cast<double>(left_walk_hits) / static_cast<double>(left_total);
        out.right_walkable = static_cast<double>(right_walk_hits) / static_cast<double>(right_total);
    }
    if (total_rock < 200 || center_total <= 0 || left_total <= 0 || right_total <= 0) return out;
    out.center_rock = static_cast<double>(center_rock_hits) / static_cast<double>(center_total);
    out.fwd_coverage = out.center_rock;

    // 3x3 形态学闭运算（先膨胀再腐蚀 1px）：弥合立体礁石表面细暗裂隙，防止同一块大巨石被岩缝切成两半导致最大连通域面积在阈值附近抖动，
    // 同时保持孤立小礁石（如 140x85px 矮礁）外轮廓尺寸零膨胀。
    Image dilated(kSubW, kSubH, 1, 0);
    for (int y = 0; y < kSubH; ++y) {
        std::uint8_t* drow = dilated.row(y);
        const int y0 = std::max(0, y - 1);
        const int y1 = std::min(kSubH - 1, y + 1);
        for (int x = 0; x < kSubW; ++x) {
            const int x0 = std::max(0, x - 1);
            const int x1 = std::min(kSubW - 1, x + 1);
            std::uint8_t mv = 0;
            for (int yy = y0; yy <= y1 && !mv; ++yy) {
                const std::uint8_t* srow = rock_mask.row(yy);
                for (int xx = x0; xx <= x1; ++xx) {
                    if (srow[xx] != 0) { mv = 255; break; }
                }
            }
            drow[x] = mv;
        }
    }
    Image closed_rock(kSubW, kSubH, 1, 0);
    for (int y = 0; y < kSubH; ++y) {
        std::uint8_t* crow = closed_rock.row(y);
        const int y0 = std::max(0, y - 1);
        const int y1 = std::min(kSubH - 1, y + 1);
        for (int x = 0; x < kSubW; ++x) {
            if (y == 0 || y == kSubH - 1 || x == 0 || x == kSubW - 1) {
                crow[x] = dilated.row(y)[x];
                continue;
            }
            const int x0 = x - 1;
            const int x1 = x + 1;
            std::uint8_t mv = 255;
            for (int yy = y0; yy <= y1 && mv; ++yy) {
                const std::uint8_t* srow = dilated.row(yy);
                for (int xx = x0; xx <= x1; ++xx) {
                    if (srow[xx] == 0) { mv = 0; break; }
                }
            }
            crow[x] = mv;
        }
    }

    int best_area = 0;
    int best_x = 0, best_y = 0, best_w = 0, best_h = 0;
    for (const auto& st : connected_components(closed_rock.view())) {
        if (st.area > best_area) {
            best_area = st.area;
            best_x = st.x;
            best_y = st.y;
            best_w = st.w;
            best_h = st.h;
        }
    }
    if (best_area <= 0) return out;

    // 连通域内部 3D 岩石棱面粗糙度核验（排除角色站位对称框 x∈[88,111], y>=55 与外圈水/草边界）：
    // 全天候实拍量化护城河：R7/R6 夜间平滑平滩 p75<=4.5, g>=6<=21%；R6 夜间真礁 & R5 黄昏真礁 p75∈[6.8,7.9], g>=6∈[31%,44%]。
    // 同时保留纯中性灰明暗折面岩崖（如上下两面硬切阴影，S_med<28 且 g>=18 占 >=3%）。
    std::vector<float> cc_grads;
    std::vector<std::uint8_t> cc_sats;
    cc_grads.reserve(static_cast<std::size_t>(best_w * best_h));
    cc_sats.reserve(static_cast<std::size_t>(best_w * best_h));
    int cc_g6 = 0;
    int cc_g18 = 0;
    const int cy0 = std::max(1, best_y);
    const int cy1 = std::min(kSubH - 1, best_y + best_h);
    const int cx0 = std::max(1, best_x);
    const int cx1 = std::min(kSubW - 1, best_x + best_w);
    for (int y = cy0; y < cy1; ++y) {
        const std::uint8_t* crow = closed_rock.row(y);
        const std::uint8_t* irow = raw_interior.row(y);
        const std::size_t row_off = static_cast<std::size_t>(y * kSubW);
        for (int x = cx0; x < cx1; ++x) {
            if (x >= 88 && x < 112 && y >= 55) continue;
            if (crow[x] == 0 || irow[x] == 0) continue;
            const std::size_t idx = row_off + static_cast<std::size_t>(x);
            const float gv = gmag[idx];
            cc_grads.push_back(gv);
            cc_sats.push_back(s_grid[idx]);
            if (gv >= 6.0f) ++cc_g6;
            if (gv >= 18.0f) ++cc_g18;
        }
    }
    bool has_3d_rock_facets = false;
    if (!cc_grads.empty()) {
        std::sort(cc_grads.begin(), cc_grads.end());
        std::sort(cc_sats.begin(), cc_sats.end());
        const std::size_t n = cc_grads.size();
        const float cc_gp75 = cc_grads[std::min(n - 1, static_cast<std::size_t>(std::lround(0.75 * static_cast<double>(n - 1))))];
        const double cc_g6_ratio = static_cast<double>(cc_g6) / static_cast<double>(n);
        const double cc_g18_ratio = static_cast<double>(cc_g18) / static_cast<double>(n);
        const double cc_s_med = static_cast<double>(cc_sats[n / 2]);
        const double smooth_share =
            (total_raw_rock > 0) ? (static_cast<double>(smooth_night_sand_px) / static_cast<double>(total_raw_rock)) : 0.0;
        const bool rich_3d_facets = (cc_gp75 >= 5.2f && cc_g6_ratio >= 0.24);
        const bool sharp_cliff_crease = (cc_g18_ratio >= 0.03 && smooth_share < 0.20 && cc_s_med < 28.0);
        has_3d_rock_facets = rich_3d_facets || sharp_cliff_crease;
    }

    out.dark_share = static_cast<double>(dark_rock) / static_cast<double>(total_rock);
    if (!has_3d_rock_facets) {
        // 无真实 3D 岩石棱面纹理（平坦暗沙/微渐变平滩）：清零巨石占比与跨度，从源头杜绝主循环误触发 mass=1 / hit=1。
        out.area_px_720 = 0;
        out.bbox_w_720 = 0;
        out.bbox_h_720 = 0;
        out.center_rock = 0.0;
        out.fwd_coverage = 0.0;
        out.v_span = 0.0;
        out.detected = false;
        return out;
    }

    out.area_px_720 = best_area * 16;
    out.bbox_w_720 = best_w * 4;
    out.bbox_h_720 = best_h * 4;
    const int top_y_720 = 60 + best_y * 4;
    const int bot_y_720 = 60 + (best_y + best_h - 1) * 4;

    auto pct_v = [&](double p) -> int {
        const int target = std::clamp(static_cast<int>(std::lround(p * static_cast<double>(total_rock - 1))), 0, total_rock - 1);
        int acc = 0;
        for (int vi = 0; vi < 256; ++vi) {
            acc += v_hist[static_cast<std::size_t>(vi)];
            if (acc > target) return vi;
        }
        return 255;
    };
    out.v_span = static_cast<double>(pct_v(0.92) - pct_v(0.12));

    // 八重立体巨石死角门槛（全天候实拍海岸尽头巨石堆 + 单测验证）：
    // 1..5 排沙滩/雪地/低矮小礁石/海面/木码头 + 平滑冷蓝灰夜间平滩与无局部棱面梯度平面；
    // 6. 正前居中走廊 x=520..760 岩石遮挡 >= 24%；
    // 7. 关键防误掉头守卫：左右两侧近前走廊 (440..640 与 640..840) 均无宽阔可通行干滩/平滩 (<18%)；
    //    若为超级贴脸宽巨石正脸（area>=75k, bbox_w>=360, center_rock>=55%），允许靠海侧脚下极窄细滩最高 28%（严格 L/R 对称）。
    const bool corridors_blocked =
        (out.left_walkable < 0.18 && out.right_walkable < 0.18) ||
        (out.area_px_720 >= 75000 && out.bbox_w_720 >= 360 && out.center_rock >= 0.55 &&
         std::min(out.left_walkable, out.right_walkable) < 0.18 &&
         std::max(out.left_walkable, out.right_walkable) < 0.28);
    out.detected = (out.area_px_720 >= 32000) &&
                   (out.bbox_w_720 >= 210) &&
                   (out.bbox_h_720 >= 152) &&
                   (bot_y_720 >= 276) &&
                   (top_y_720 <= 252) &&
                   (out.center_rock >= 0.24) &&
                   corridors_blocked &&
                   (out.v_span >= 24.0) &&
                   (out.dark_share >= 0.15 && out.dark_share <= 0.94);
    return out;
}

std::vector<BeachCollectible> detect_beach_collectibles(const ImageView& frame_bgr,
                                                        const ImageView& ocean_mask_small) {
    std::vector<BeachCollectible> out;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return out;
    if (is_map_overlay_frame(frame_bgr)) return out;

    const Image small = downsample_work(frame_bgr);
    const Image hsv = bgr_to_hsv(small.view());
    const Image gray = to_gray8(small.view());
    Image valid = build_hud_valid_mask_small(kWorkW, kWorkH, false);

    // 补充遮蔽手机端冲刺钮 (920,545,84x84)、主动作钮上半弧 (1044,454) 与右侧食物/工具竖列 (x>=1100,y>=200)。
    const int sprint_x = kWorkW * 912 / 1280;
    const int sprint_y = kWorkH * 536 / 720;
    const int cast_x = kWorkW * 1040 / 1280;
    const int cast_y = kWorkH * 448 / 720;
    const int rcol_x = kWorkW * 1100 / 1280;
    const int rcol_y = kWorkH * 200 / 720;
    for (int y = 0; y < kWorkH; ++y) {
        std::uint8_t* vr = valid.row(y);
        for (int x = 0; x < kWorkW; ++x) {
            if ((x >= sprint_x && y >= sprint_y) ||
                (x >= cast_x && y >= cast_y) ||
                (x >= rcol_x && y >= rcol_y)) {
                vr[x] = 0;
            }
        }
    }

    // 1. 拒绝底部奶白对话气泡 (360..920, 535..680)，防止对话框场景误报。
    {
        int bub_tot = 0, bub_cream = 0;
        for (int y = kWorkH * 535 / 720; y < kWorkH * 680 / 720; ++y) {
            const std::uint8_t* br = small.row(y);
            for (int x = kWorkW * 360 / 1280; x < kWorkW * 920 / 1280; ++x) {
                ++bub_tot;
                const int b = br[x * 3 + 0], g = br[x * 3 + 1], r = br[x * 3 + 2];
                if (r >= 215 && g >= 205 && b >= 175 && r >= b) ++bub_cream;
            }
        }
        if (bub_tot > 0 && static_cast<double>(bub_cream) / bub_tot >= 0.48) {
            return out;
        }
    }

    // 1b. 地图底栏快速兜底（兼容 55_map_npc 等弹出 NPC 侧栏导致局部方差微升的场景）。
    {
        int bar_tot = 0, bar_hit = 0;
        const int by0 = kWorkH * 91 / 100;
        const int by1 = std::max(by0 + 1, kWorkH * 98 / 100);
        const int bx0 = kWorkW * 8 / 100;
        const int bx1 = std::max(bx0 + 1, kWorkW * 85 / 100);
        for (int y = by0; y < by1; ++y) {
            const std::uint8_t* br = small.row(y);
            for (int x = bx0; x < bx1; ++x) {
                ++bar_tot;
                const int b = br[x * 3 + 0], g = br[x * 3 + 1], r = br[x * 3 + 2];
                if (std::abs(b - 59) <= 10 && std::abs(g - 64) <= 10 && std::abs(r - 65) <= 10 && r >= b) {
                    ++bar_hit;
                }
            }
        }
        if (bar_tot > 0 && static_cast<double>(bar_hit) / bar_tot >= 0.72) {
            return out;
        }
    }

    const bool has_om = !ocean_mask_small.empty() && ocean_mask_small.channels() == 1 &&
                        ocean_mask_small.width() == kWorkW && ocean_mask_small.height() == kWorkH;
    const int valid_total = std::max(1, count_nonzero(valid.view()));
    const int ocean_px = has_om ? count_nonzero(ocean_mask_small) : 0;
    const bool has_ocean = (ocean_px >= area_from_720(2880));

    // 2. 拒绝手机菜单/商店/百科等高亮度奶白平涂 UI 面板（海边打开手机菜单时右侧仍可见海面，故不以 ocean_ratio 豁免）。
    {
        int pa_tot = 0, pa_flat = 0;
        for (int y = kWorkH * 140 / 720; y < kWorkH * 590 / 720; ++y) {
            const std::uint8_t* br = small.row(y);
            for (int x = kWorkW * 90 / 1280; x < kWorkW * 595 / 1280; ++x) {
                ++pa_tot;
                const int b = br[x * 3 + 0], g = br[x * 3 + 1], r = br[x * 3 + 2];
                if (r >= 220 && g >= 210 && b >= 170) ++pa_flat;
            }
        }
        int dk_tot = 0, dk_cream = 0;
        for (int y = kWorkH * 565 / 720; y < kWorkH * 705 / 720; ++y) {
            const std::uint8_t* br = small.row(y);
            for (int x = kWorkW * 100 / 1280; x < kWorkW * 570 / 1280; ++x) {
                ++dk_tot;
                const int b = br[x * 3 + 0], g = br[x * 3 + 1], r = br[x * 3 + 2];
                if (r >= 205 && g >= 195 && b >= 160) ++dk_cream;
            }
        }
        if (pa_tot > 0 && dk_tot > 0 &&
            (static_cast<double>(pa_flat) / pa_tot) >= 0.30 &&
            (static_cast<double>(dk_cream) / dk_tot) >= 0.25) {
            return out;
        }
    }

    // 3. 320x180 局部拉普拉斯平滑度，用于剔除草地/建筑/UI 文字纹理，不腐蚀外环 raw_sand。
    std::vector<float> lap(static_cast<std::size_t>(kWorkW * kWorkH), 0.0f);
    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* rm = gray.row(std::max(0, y - 1));
        const std::uint8_t* rc = gray.row(y);
        const std::uint8_t* rp = gray.row(std::min(kWorkH - 1, y + 1));
        for (int x = 0; x < kWorkW; ++x) {
            const int xm = std::max(0, x - 1);
            const int xp = std::min(kWorkW - 1, x + 1);
            const int v = 4 * static_cast<int>(rc[x]) - rm[x] - rp[x] - rc[xm] - rc[xp];
            lap[static_cast<std::size_t>(y * kWorkW + x)] = static_cast<float>(std::abs(v));
        }
    }
    auto is_smooth_3x3 = [&](int x, int y) -> bool {
        float sum = 0.0f;
        for (int dy = -1; dy <= 1; ++dy) {
            const int yy = std::clamp(y + dy, 0, kWorkH - 1);
            for (int dx = -1; dx <= 1; ++dx) {
                const int xx = std::clamp(x + dx, 0, kWorkW - 1);
                sum += lap[static_cast<std::size_t>(yy * kWorkW + xx)];
            }
        }
        return (sum / 9.0f) <= 7.0f;
    };

    Image raw_warm(kWorkW, kWorkH, 1, 0);
    Image raw_cool(kWorkW, kWorkH, 1, 0);
    Image sm_warm(kWorkW, kWorkH, 1, 0);
    Image sm_cool(kWorkW, kWorkH, 1, 0);
    std::vector<float> lf(static_cast<std::size_t>(kWorkW * kWorkH), 0.0f);
    std::vector<float> af(static_cast<std::size_t>(kWorkW * kWorkH), 0.0f);
    std::vector<float> bf(static_cast<std::size_t>(kWorkW * kWorkH), 0.0f);
    int blue_ctx_cnt = 0;

    for (int y = 0; y < kWorkH; ++y) {
        const std::uint8_t* vr = valid.row(y);
        const std::uint8_t* br = small.row(y);
        const std::uint8_t* hr = hsv.row(y);
        const std::uint8_t* om = has_om ? ocean_mask_small.row(y) : nullptr;
        for (int x = 0; x < kWorkW; ++x) {
            const std::uint8_t bv = br[x * 3 + 0];
            const std::uint8_t gv = br[x * 3 + 1];
            const std::uint8_t rv = br[x * 3 + 2];
            double l = 0.0, a = 0.0, lb = 0.0;
            bgr_to_lab_pixel(bv, gv, rv, l, a, lb);
            const auto idx = static_cast<std::size_t>(y * kWorkW + x);
            lf[idx] = static_cast<float>(l);
            af[idx] = static_cast<float>(a);
            bf[idx] = static_cast<float>(lb);

            if (vr[x] == 0) continue;
            const int h = hr[x * 3 + 0], s = hr[x * 3 + 1], v = hr[x * 3 + 2];
            if (h >= 80 && h <= 122 && s >= 55 && v >= 45 && static_cast<int>(bv) >= static_cast<int>(rv) + 15) {
                ++blue_ctx_cnt;
            }
            if (om && om[x] != 0) continue;

            // 显式排除高饱和珊瑚红/粉/鲜橙像素，避免珊瑚混入 sand_mask 污染局部 LAB 背景估计。
            const bool is_coral_tint = ((h <= 11 || h >= 164) && s >= 65 && v >= 95);
            if (is_coral_tint) continue;

            const bool warm_ok = (h >= 12 && h <= 34 && s >= 22 && s <= 130 && v >= 105 && v <= 240 &&
                                  (static_cast<int>(rv) - static_cast<int>(bv)) >= 16);
            // 兼容黄昏/月光/冬季冷紫灰沙滩（实机 64a..73b 实测 RGB≈72..130, H∈[112,162], S∈[14,50]）。
            const bool cool_ok = (h >= 112 && h <= 162 && s >= 14 && s <= 50 && v >= 62 && v <= 155 &&
                                  std::abs(static_cast<int>(rv) - static_cast<int>(bv)) <= 24 &&
                                  std::abs(static_cast<int>(rv) - static_cast<int>(gv)) <= 18);
            if (warm_ok) {
                raw_warm.row(y)[x] = 255;
                if (is_smooth_3x3(x, y)) sm_warm.row(y)[x] = 255;
            } else if (cool_ok) {
                raw_cool.row(y)[x] = 255;
                if (is_smooth_3x3(x, y)) sm_cool.row(y)[x] = 255;
            }
        }
    }

    const double blue_ratio = static_cast<double>(blue_ctx_cnt) / valid_total;
    const Image open_warm = morph_open_binary(sm_warm.view(), 3);
    const Image open_cool = morph_open_binary(sm_cool.view(), 3);
    const int w_cnt = count_nonzero(open_warm.view());
    const int c_cnt = count_nonzero(open_cool.view());

    Image sand_bg;
    const Image* sand_ring = nullptr;
    if (c_cnt >= w_cnt && c_cnt >= area_from_720(22400)) {
        if (!has_ocean && blue_ratio < 0.08) return out;
        sand_bg = filter_components_custom(open_cool.view(), [](const ComponentStat& st, const std::vector<int>& pts) {
            if (st.area < area_from_720(9600)) return false;
            double sum_y = 0.0;
            for (int p : pts) sum_y += static_cast<double>(p / kWorkW);
            return (sum_y / static_cast<double>(pts.size())) >= (kWorkH * 300.0 / 720.0);
        });
        if (count_nonzero(sand_bg.view()) < area_from_720(22400)) return out;
        sand_ring = &raw_cool;
    } else if (w_cnt >= area_from_720(15000)) {
        if (!has_ocean && blue_ratio < 0.08) return out;
        const int top_h = kWorkH * 288 / 720;
        const int top_valid = std::max(1, count_nonzero(valid.view(), {0, 0, kWorkW, top_h}));
        const double top_warm =
            static_cast<double>(count_nonzero(open_warm.view(), {0, 0, kWorkW, top_h})) / top_valid;
        if (top_warm > 0.55 && !has_ocean && blue_ratio < 0.12) return out;
        sand_bg = filter_components_custom(open_warm.view(), [](const ComponentStat& st, const std::vector<int>&) {
            return st.area >= area_from_720(8000);
        });
        if (count_nonzero(sand_bg.view()) < area_from_720(15000)) return out;
        sand_ring = &raw_warm;
    } else {
        return out;
    }

    const auto bg_l = masked_gaussian_blur(lf, sand_bg.view(), kWorkW, kWorkH, 6.0);
    const auto bg_a = masked_gaussian_blur(af, sand_bg.view(), kWorkW, kWorkH, 6.0);
    const auto bg_b = masked_gaussian_blur(bf, sand_bg.view(), kWorkW, kWorkH, 6.0);

    // 紧凑玩家躯干/头部排除盒 (720p: x∈[604,676), y∈[300,464))，避免误切脚边近景珊瑚。
    const int px0 = kWorkW * 604 / 1280;
    const int px1 = kWorkW * 676 / 1280;
    const int py0 = kWorkH * 300 / 720;
    const int py1 = kWorkH * 464 / 720;
    auto in_player_core = [&](int x, int y) -> bool {
        return x >= px0 && x < px1 && y >= py0 && y < py1;
    };

    Image cand(kWorkW, kWorkH, 1, 0);
    for (int y = kWorkH * 150 / 720; y < kWorkH * 560 / 720; ++y) {
        const std::uint8_t* vr = valid.row(y);
        const std::uint8_t* sr = sand_ring->row(y);
        const std::uint8_t* om = has_om ? ocean_mask_small.row(y) : nullptr;
        for (int x = kWorkW * 120 / 1280; x < kWorkW * 1160 / 1280; ++x) {
            if (vr[x] == 0 || sr[x] != 0 || (om && om[x] != 0) || in_player_core(x, y)) continue;
            const auto idx = static_cast<std::size_t>(y * kWorkW + x);
            const double dl = lf[idx] - bg_l[idx];
            const double dab = std::hypot(af[idx] - bg_a[idx], bf[idx] - bg_b[idx]);
            const double sal = std::hypot(std::max(0.0, dl), dab);
            // 保留亮白贝壳/标签、高色度珊瑚（含亮沙滩上偏深饱和红/粉珊瑚），仍拒绝低色度暗脚印。
            const bool bright_pop = (dl >= 15.0);
            const bool chroma_pop = (dab >= 17.0 && dl >= -5.0);
            const bool deep_coral_pop = (dab >= 26.0 && dl >= -26.0);
            if ((bright_pop || chroma_pop || deep_coral_pop) && sal >= 25.0) {
                cand.row(y)[x] = 255;
            }
        }
    }

    const double sx = static_cast<double>(frame_bgr.width()) / kWorkW;
    const double sy = static_cast<double>(frame_bgr.height()) / kWorkH;
    (void)filter_components_custom(cand.view(), [&](const ComponentStat& st, const std::vector<int>& pts) {
        const int a720 = static_cast<int>(std::lround(st.area * kAreaTo720));
        // 放宽近景大珊瑚/连带白标签上限至 9600 (原 3800 过紧)。
        if (a720 < 64 || a720 > 9600) return false;

        // 使用未腐蚀的 sand_ring 统计 5px 外环沙滩占比（分母排除 HUD 与玩家躯干），阈值 0.56 兼容湿沙/近身边缘。
        int ring = 0, sand_on = 0;
        const int rx0 = std::max(0, st.x - 5), ry0 = std::max(0, st.y - 5);
        const int rx1 = std::min(kWorkW - 1, st.x + st.w + 4), ry1 = std::min(kWorkH - 1, st.y + st.h + 4);
        for (int y = ry0; y <= ry1; ++y) {
            const std::uint8_t* vr = valid.row(y);
            const std::uint8_t* sr = sand_ring->row(y);
            for (int x = rx0; x <= rx1; ++x) {
                if (x >= st.x && x < st.x + st.w && y >= st.y && y < st.y + st.h) continue;
                if (vr[x] == 0 || in_player_core(x, y)) continue;
                ++ring;
                if (sr[x] != 0) ++sand_on;
            }
        }
        if (ring < 12 || static_cast<double>(sand_on) / ring < 0.56) return false;

        // 取连通域内 85 分位显著度，避免单中心像素恰好落在空心/暗色文字处导致显著度失真。
        std::vector<double> sals;
        sals.reserve(pts.size());
        for (int p : pts) {
            const auto idx = static_cast<std::size_t>(p);
            const double dl = lf[idx] - bg_l[idx];
            const double dab = std::hypot(af[idx] - bg_a[idx], bf[idx] - bg_b[idx]);
            sals.push_back(std::hypot(std::max(0.0, dl), dab));
        }
        const std::size_t p85_idx = std::min(sals.size() - 1, (sals.size() * 85u) / 100u);
        std::nth_element(sals.begin(), sals.begin() + static_cast<std::ptrdiff_t>(p85_idx), sals.end());
        const double sal = sals[p85_idx];

        const int cx = static_cast<int>(std::lround((st.x + st.w * 0.5) * sx));
        const int cy = static_cast<int>(std::lround((st.y + st.h * 0.5) * sy));
        out.push_back({{cx, cy},
                       {static_cast<int>(st.x * sx), static_cast<int>(st.y * sy),
                        std::max(1, static_cast<int>(st.w * sx)), std::max(1, static_cast<int>(st.h * sy))},
                       sal,
                       a720});
        return false;
    });

    std::sort(out.begin(), out.end(), [](const BeachCollectible& a, const BeachCollectible& b) {
        return a.saliency > b.saliency;
    });
    return out;
}

InlandWaterSceneSegment segment_inland_water_scene(const ImageView& frame_bgr,
                                                   const CoordMapper* mapper,
                                                   const InlandSegmenterAI* inland_seg,
                                                   bool allow_onnx) {
    InlandWaterSceneSegment out{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return out;
    }
    out.size = {frame_bgr.width(), frame_bgr.height()};
    const int min_px = std::max(
        2500,
        static_cast<int>(std::lround(0.015 * static_cast<double>(out.size.width) *
                                     static_cast<double>(out.size.height))));

    // 1. 优先运行 4 类 inland_seg.onnx：同帧产出白线（类别 1）、内陆水域（类别 2）与耕种土路（类别 3）。
    if (allow_onnx && inland_seg != nullptr && inland_seg->ready()) {
        if (auto seg = inland_seg->segment(frame_bgr, frame_bgr.width(), frame_bgr.height()); seg.has_value()) {
            out.white_line_mask = std::move(seg->white_line_mask);
            out.soil_mask = std::move(seg->soil_mask);
            out.soil_px = seg->soil_px;
            if (seg->water_px >= min_px && !seg->water_mask_small.empty()) {
                out.from_onnx = true;
                out.valid = true;
                out.water_px = seg->water_px;
                out.water.mask_small = resize(seg->water_mask_small.view(), kWorkW, kWorkH, InterpMode::Nearest);
                out.water.river_ratio = seg->water_ratio;
                out.water.river_area_720 = static_cast<int>(std::lround(seg->water_ratio * 1280.0 * 720.0));
                out.hud_valid = build_pond_hud_valid_mask_small(
                    out.water.mask_small.width(), out.water.mask_small.height(), mapper);
                return out;
            }
        }
    }

    // 2. 未加载或水域像素未达标时回退 segment_river_water（兼容普通河岸、雪地青绿水与日落水色）。
    out.water = segment_river_water(frame_bgr);
    const bool river_ok = !out.water.rejected_map_overlay && !out.water.rejected_coastal_beach &&
                          out.water.river_ratio >= 0.025 && !out.water.mask_small.empty();
    if (river_ok) {
        out.valid = true;
        const double total_frame = static_cast<double>(frame_bgr.width()) * static_cast<double>(frame_bgr.height());
        out.water_px = static_cast<int>(std::lround(out.water.river_ratio * total_frame));
        out.hud_valid = build_pond_hud_valid_mask_small(
            out.water.mask_small.width(), out.water.mask_small.height(), mapper);
    }
    return out;
}

WaterMaskMetrics compute_water_mask_metrics(const ImageView& water_mask_small,
                                            const CoordMapper* mapper,
                                            bool bazaar_layout,
                                            const ImageView& exclude_mask_a,
                                            const ImageView& exclude_mask_b) {
    WaterMaskMetrics out{};
    if (water_mask_small.empty() || water_mask_small.channels() != 1) {
        return out;
    }

    Image owned_mask;
    ImageView mask = water_mask_small;
    if (mask.width() != kWorkW || mask.height() != kWorkH) {
        owned_mask = resize(mask, kWorkW, kWorkH, InterpMode::Nearest);
        mask = owned_mask.view();
    }

    const int w = mask.width();
    const int h = mask.height();
    const Image hud_valid = build_hud_valid_mask_small(w, h, bazaar_layout, mapper);

    auto sample_excluded = [](const ImageView& ex, int x, int y, int dst_w, int dst_h) -> bool {
        if (ex.empty() || ex.channels() != 1) return false;
        if (ex.width() == dst_w && ex.height() == dst_h) {
            return ex.row(y)[x] != 0;
        }
        const int sx = std::clamp(static_cast<int>(static_cast<long long>(x) * ex.width() / dst_w), 0, ex.width() - 1);
        const int sy = std::clamp(static_cast<int>(static_cast<long long>(y) * ex.height() / dst_h), 0, ex.height() - 1);
        return ex.row(sy)[sx] != 0;
    };

    double sum_w = 0.0;
    double sum_wx = 0.0;
    double sum_wy = 0.0;
    int hud_px = 0;
    int water_px = 0;

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* hr = hud_valid.row(y);
        const std::uint8_t* mr = mask.row(y);
        const double y_norm = (static_cast<double>(y) + 0.5) / static_cast<double>(h);
        // 压低岸脚零散水渍（y_norm > 0.62 权重降至 0.25）与极顶地平线，突出前向抛竿带 [0.12, 0.58]。
        double row_weight = 1.0;
        if (y_norm > 0.62) {
            row_weight = 0.25;
        } else if (y_norm > 0.58) {
            const double t = (y_norm - 0.58) / 0.04;
            row_weight = 1.0 - 0.75 * t;
        } else if (y_norm < 0.12) {
            row_weight = 0.65;
        }
        for (int x = 0; x < w; ++x) {
            if (hr[x] == 0) continue;
            ++hud_px;
            if (mr[x] == 0) continue;
            if (sample_excluded(exclude_mask_a, x, y, w, h) || sample_excluded(exclude_mask_b, x, y, w, h)) {
                continue;
            }
            ++water_px;
            const double x_norm = (static_cast<double>(x) + 0.5) / static_cast<double>(w);
            sum_w += row_weight;
            sum_wx += row_weight * x_norm;
            sum_wy += row_weight * y_norm;
        }
    }

    out.hud_valid_px = hud_px;
    out.valid_water_px = water_px;
    out.water_ratio = (hud_px > 0) ? (static_cast<double>(water_px) / static_cast<double>(hud_px)) : 0.0;
    if (sum_w > 1e-6) {
        out.centroid_x_norm = std::clamp(sum_wx / sum_w, 0.0, 1.0);
        out.centroid_y_norm = std::clamp(sum_wy / sum_w, 0.0, 1.0);
    }
    return out;
}

} // namespace petit
