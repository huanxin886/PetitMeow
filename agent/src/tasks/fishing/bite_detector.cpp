#include "petit/bite_detector.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <tuple>

#include "petit/common/math/angle.hpp"
#include "petit/png_loader.hpp"

namespace petit {

namespace {

using common::kPi;
constexpr int kRingOuterSamples = 32;
constexpr int kWaveOuterSamples = 24;
constexpr int kRingInnerSamples = 18;

struct TrigTables {
    std::array<double, kRingOuterSamples> cos32{};
    std::array<double, kRingOuterSamples> sin32{};
    std::array<double, kWaveOuterSamples> cos24{};
    std::array<double, kWaveOuterSamples> sin24{};
    std::array<double, kRingInnerSamples> cos18{};
    std::array<double, kRingInnerSamples> sin18{};

    TrigTables() {
        for (int i = 0; i < kRingOuterSamples; ++i) {
            const double ang = (2.0 * kPi * i) / kRingOuterSamples;
            cos32[static_cast<std::size_t>(i)] = std::cos(ang);
            sin32[static_cast<std::size_t>(i)] = std::sin(ang);
        }
        for (int i = 0; i < kWaveOuterSamples; ++i) {
            const double ang = (2.0 * kPi * i) / kWaveOuterSamples;
            cos24[static_cast<std::size_t>(i)] = std::cos(ang);
            sin24[static_cast<std::size_t>(i)] = std::sin(ang);
        }
        for (int i = 0; i < kRingInnerSamples; ++i) {
            const double ang = (2.0 * kPi * i) / kRingInnerSamples;
            cos18[static_cast<std::size_t>(i)] = std::cos(ang);
            sin18[static_cast<std::size_t>(i)] = std::sin(ang);
        }
    }
};

const TrigTables& ring_trig() {
    static const TrigTables kTables{};
    return kTables;
}

// 纯整数暖金 / 暗黄波像素判据：
// 覆盖明亮金环 (75,211,248)、暗光压暗环 (75,164,174) 与外扩黄波 (78,144,137)，
// 同时排除纯白水花 ((R+G)/2-B 偏低)、青蓝海水 (R-B < 0) 与暗灰按钮。
inline bool is_warm_ring_or_wave_bgr(const std::uint8_t* p) noexcept {
    const int b = p[0], g = p[1], r = p[2];
    return r >= 132 && g >= 132 &&
           (r - b) >= 48 && (g - b) >= 42 &&
           (((r + g) >> 1) - b) >= 52 &&
           std::abs(r - g) <= 60;
}

// 收线渔轮白心守卫（纯整数等价 S <= 45 && V >= 185）：用于 WaitBite 排除已入收线态的白轮误触。
inline bool is_spool_white_bgr(const std::uint8_t* p) noexcept {
    const int b = p[0], g = p[1], r = p[2];
    const int mx = std::max({b, g, r});
    if (mx < 185) return false;
    const int mn = std::min({b, g, r});
    return (mx - mn) * 255 <= 45 * mx;
}

inline int fast_luma_bgr(const std::uint8_t* p) noexcept {
    return (static_cast<int>(p[0]) + (static_cast<int>(p[1]) << 1) + static_cast<int>(p[2])) >> 2;
}

inline bool is_gate_gold_hsv(const std::uint8_t* p) {
    const int b = p[0], g = p[1], r = p[2];
    // 快速 RGB 早退，避免对蓝/绿/暗背景调用 HSV 转换。
    if (r < 155 || g < 110 || (r - b) < 42 || (g - b) < 18) {
        return false;
    }
    std::uint8_t hh = 0, ss = 0, vv = 0;
    bgr_to_hsv_pixel(p[0], p[1], p[2], hh, ss, vv);
    return hh >= 12 && hh <= 36 && ss >= 80 && vv >= 155;
}

struct DeduplicatedCenter {
    int cx = 0;
    int cy = 0;
    bool scan_outer_wave = false;
};

// 解析并按 2*s 欧氏距离去重主按钮候选圆心：
// - 始终以 mapper.cast_stick_center() 为首选（全量保留自定义 overrides 优先级）；
// - 窄屏/16:10 (vertical_scale < 0.999) 追加底锚候选；
// - include_cast_button_fallback 仅用于静态无状态接口兼容待机 cast_button (1136,546)。
std::vector<DeduplicatedCenter> resolve_cast_button_centers(const CoordMapper& mapper,
                                                            bool include_cast_button_fallback) {
    const double s = std::max(0.25, mapper.scale());
    const double dedup_sq = (2.0 * s) * (2.0 * s);
    std::vector<DeduplicatedCenter> out;
    out.reserve(4);
    auto push_unique = [&](Point pt, bool scan_wave) {
        for (auto& existing : out) {
            const double dx = static_cast<double>(pt.x - existing.cx);
            const double dy = static_cast<double>(pt.y - existing.cy);
            if (dx * dx + dy * dy < dedup_sq) {
                existing.scan_outer_wave = existing.scan_outer_wave || scan_wave;
                return;
            }
        }
        out.push_back({pt.x, pt.y, scan_wave});
    };

    push_unique(mapper.cast_stick_center(), true);
    if (mapper.vertical_scale() < 0.999) {
        push_unique(mapper.bottom_anchored_point("cast_stick_center"), true);
        push_unique(mapper.bottom_anchored_point("cast_button"), false);
    }
    if (include_cast_button_fallback) {
        push_unique(mapper.point("cast_button"), false);
    }
    return out;
}

double sample_cast_button_gold_ring(const ImageView& frame_bgr,
                                    const CoordMapper& mapper,
                                    int* out_sampled_pixels,
                                    double max_inner_ratio = BiteDetector::kGoldRingMaxInnerRatio) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return 0.0;
    }
    const int w = frame_bgr.width();
    const int h = frame_bgr.height();
    const double s = std::max(0.25, mapper.scale());
    const TrigTables& trig = ring_trig();
    const auto centers = resolve_cast_button_centers(mapper, /*include_cast_button_fallback=*/true);

    constexpr std::array<double, 5> kRingRadii720 = {60.0, 66.0, 72.0, 78.0, 84.0};
    constexpr std::array<double, 3> kWaveRadii720 = {96.0, 102.0, 108.0};

    int sampled = 0;
    double best_ratio = 0.0;
    for (const auto& c : centers) {
        const double cx = static_cast<double>(c.cx);
        const double cy = static_cast<double>(c.cy);
        // 先核查内圈 r=38*s 非暖金，防止满屏金黄沙滩或实心黄钮误报。
        int inner_gold = 0;
        int inner_valid = 0;
        const double r_in = 38.0 * s;
        for (int i = 0; i < kRingInnerSamples; ++i) {
            const int ix = static_cast<int>(std::lround(cx + r_in * trig.cos18[static_cast<std::size_t>(i)]));
            const int iy = static_cast<int>(std::lround(cy + r_in * trig.sin18[static_cast<std::size_t>(i)]));
            if (ix < 0 || ix >= w || iy < 0 || iy >= h) continue;
            ++inner_valid;
            ++sampled;
            if (is_warm_ring_or_wave_bgr(frame_bgr.ptr(ix, iy))) ++inner_gold;
        }
        if (inner_valid == 0 ||
            (static_cast<double>(inner_gold) / inner_valid) > max_inner_ratio) {
            continue;
        }

        // 核查外围背景参照环 r=114*s，防止按钮处于大面积暖金沙滩/强光下误把背景当金环。
        int env_gold = 0;
        int env_valid = 0;
        const double r_env = 114.0 * s;
        for (int i = 0; i < 16; ++i) {
            const int idx32 = i * 2;
            const int ex = static_cast<int>(std::lround(cx + r_env * trig.cos32[static_cast<std::size_t>(idx32)]));
            const int ey = static_cast<int>(std::lround(cy + r_env * trig.sin32[static_cast<std::size_t>(idx32)]));
            if (ex < 0 || ex >= w || ey < 0 || ey >= h) continue;
            ++env_valid;
            ++sampled;
            if (is_warm_ring_or_wave_bgr(frame_bgr.ptr(ex, ey))) ++env_gold;
        }
        const double env_warm_ratio =
            (env_valid > 0) ? (static_cast<double>(env_gold) / static_cast<double>(env_valid)) : 0.0;

        for (double rad_720 : kRingRadii720) {
            const double rad = rad_720 * s;
            int hits = 0;
            int q_hits[4] = {0, 0, 0, 0};
            for (int i = 0; i < kRingOuterSamples; ++i) {
                const int ox = static_cast<int>(std::lround(cx + rad * trig.cos32[static_cast<std::size_t>(i)]));
                const int oy = static_cast<int>(std::lround(cy + rad * trig.sin32[static_cast<std::size_t>(i)]));
                if (ox < 0 || ox >= w || oy < 0 || oy >= h) continue;
                ++sampled;
                if (is_warm_ring_or_wave_bgr(frame_bgr.ptr(ox, oy))) {
                    ++hits;
                    ++q_hits[(i * 4) / kRingOuterSamples];
                }
            }
            // 必须是闭合 4 象限完整金环（每象限 >= 2 点），且与外围背景有明显对比度，严禁单侧/局部暖色像素误触发。
            const bool full_ring = (q_hits[0] >= 2 && q_hits[1] >= 2 && q_hits[2] >= 2 && q_hits[3] >= 2);
            const double ratio = static_cast<double>(hits) / kRingOuterSamples;
            const bool contrast_ok = (env_warm_ratio < 0.35) || (ratio >= env_warm_ratio + 0.25);
            if (full_ring && contrast_ok && ratio > best_ratio) {
                best_ratio = ratio;
            }
        }
        if (c.scan_outer_wave) {
            for (double rad_720 : kWaveRadii720) {
                const double rad = rad_720 * s;
                int hits = 0;
                int q_hits[4] = {0, 0, 0, 0};
                for (int i = 0; i < kWaveOuterSamples; ++i) {
                    const int ox = static_cast<int>(std::lround(cx + rad * trig.cos24[static_cast<std::size_t>(i)]));
                    const int oy = static_cast<int>(std::lround(cy + rad * trig.sin24[static_cast<std::size_t>(i)]));
                    if (ox < 0 || ox >= w || oy < 0 || oy >= h) continue;
                    ++sampled;
                    if (is_warm_ring_or_wave_bgr(frame_bgr.ptr(ox, oy))) {
                        ++hits;
                        ++q_hits[(i * 4) / kWaveOuterSamples];
                    }
                }
                const bool full_wave = (q_hits[0] >= 2 && q_hits[1] >= 2 && q_hits[2] >= 2 && q_hits[3] >= 2);
                const double ratio = static_cast<double>(hits) / kWaveOuterSamples;
                const bool contrast_ok = (env_warm_ratio < 0.35) || (ratio >= env_warm_ratio + 0.25);
                if (full_wave && contrast_ok && ratio > best_ratio) {
                    best_ratio = ratio;
                }
            }
        }
    }
    if (out_sampled_pixels != nullptr) {
        *out_sampled_pixels += sampled;
    }
    return best_ratio;
}

} // namespace

bool BiteDetector::set_template(const Image& template_bgr, double ui_scale) {
    if (template_bgr.empty() || template_bgr.channels() < 3) {
        return false;
    }
    base_template_ = to_bgr24(template_bgr.view());
    tpl_scale_ = 1.0;
    if (ellipse_kernel_15_.empty()) {
        ellipse_kernel_15_ = make_ellipse_kernel(15, 15);
    }
    rebuild_pyramid(ui_scale > 0.05 ? ui_scale : 1.0);
    return ready();
}

Result<bool> BiteDetector::load_from_resolver(const ResourceResolver& resolver, double ui_scale) {
    const auto path = resolver.resolve_image("fishing/bite_icon.png");
    if (!path.has_value()) {
        return Result<bool>::failure("缺少咬钩模板 fishing/bite_icon.png");
    }
    auto img = load_png_file(*path);
    if (!img.ok()) {
        return Result<bool>::failure("加载咬钩模板失败: " + img.error);
    }
    base_template_ = to_bgr24(img.value.view());
    if (base_template_.empty()) {
        return Result<bool>::failure("咬钩模板格式非法（需要 BGR/BGRA）: " + path->string());
    }
    tpl_scale_ = resolver.resolve_image_scale_factor("fishing/bite_icon.png");
    if (ellipse_kernel_15_.empty()) {
        ellipse_kernel_15_ = make_ellipse_kernel(15, 15);
    }
    rebuild_pyramid((ui_scale > 0.05 ? ui_scale : 1.0) * tpl_scale_);
    return Result<bool>::success(true);
}

void BiteDetector::ensure_ui_scale(double ui_scale) {
    if (base_template_.empty() || ui_scale <= 0.05) {
        return;
    }
    const double eff_ui = ui_scale * tpl_scale_;
    if (std::abs(eff_ui - built_ui_scale_) > 1e-3) {
        rebuild_pyramid(eff_ui);
    }
}

void BiteDetector::rebuild_pyramid(double ui_scale) {
    templates_full_.clear();
    templates_half_.clear();
    max_bite_dim_ = 0;
    built_ui_scale_ = ui_scale;

    const int bw = base_template_.width();
    const int bh = base_template_.height();
    for (double rel_s : kScales) {
        const double eff_s = rel_s * ui_scale;
        const int tw = std::max(8, static_cast<int>(std::lround(bw * eff_s)));
        const int th = std::max(8, static_cast<int>(std::lround(bh * eff_s)));
        const InterpMode interp = (eff_s < 1.0) ? InterpMode::Area : InterpMode::Bicubic;
        Image tpl = (tw == bw && th == bh) ? base_template_.clone()
                                           : resize(base_template_.view(), tw, th, interp);
        max_bite_dim_ = std::max({max_bite_dim_, tw, th});

        // 同步预生成 0.5x 金字塔模板（最小 5x5），供亮金铺屏时粗搜定位，禁止全图全分辨率回退。
        const int hw = std::max(5, static_cast<int>(std::lround(tw * 0.5)));
        const int hh = std::max(5, static_cast<int>(std::lround(th * 0.5)));
        Image tpl_half = resize(tpl.view(), hw, hh, InterpMode::Area);

        templates_full_.push_back({rel_s, std::move(tpl)});
        templates_half_.push_back({rel_s, std::move(tpl_half)});
    }
}

std::optional<BiteHit> BiteDetector::match_in_crop(const ImageView& crop,
                                                   int offset_x,
                                                   int offset_y,
                                                   std::optional<BiteHit> current_best,
                                                   bool from_dim,
                                                   bool from_pyramid,
                                                   const BiteDetectThresholds& thr) const {
    if (crop.empty()) {
        return current_best;
    }
    for (const auto& item : templates_full_) {
        const int tw = item.bgr.width();
        const int th = item.bgr.height();
        if (crop.width() < tw || crop.height() < th) {
            continue;
        }
        const MatchResult cc = match_template_best(crop, item.bgr.view(), MatchMethod::CCoeffNormed);
        if (!cc.valid || cc.score < thr.cc_threshold) {
            continue;
        }
        const ImageView patch = crop.subview({cc.location.x, cc.location.y, tw, th});
        const double sq = match_patch_score(patch, item.bgr.view(), MatchMethod::OneMinusSqDiffNormed);
        if (sq < thr.sq_threshold) {
            continue;
        }
        BiteHit candidate;
        candidate.box = {offset_x + cc.location.x, offset_y + cc.location.y, tw, th};
        candidate.cc_score = cc.score;
        candidate.sq_score = sq;
        candidate.scale = item.scale;
        candidate.from_dim_mode = from_dim;
        candidate.from_pyramid = from_pyramid;
        if (!current_best.has_value() ||
            std::tie(candidate.cc_score, candidate.sq_score) >
                std::tie(current_best->cc_score, current_best->sq_score)) {
            current_best = candidate;
        }
    }
    return current_best;
}

Rect BiteDetector::fast_bite_local_roi(Point bobber,
                                       const CoordMapper& mapper,
                                       int frame_w,
                                       int frame_h) {
    if (frame_w <= 0 || frame_h <= 0) return {};
    const Rect base = mapper.roi("bite_search").clamped(frame_w, frame_h);
    if (base.empty()) return {};
    const double s = std::max(0.25, mapper.scale());
    const int half_w = std::max(16, static_cast<int>(std::lround(120.0 * s)));
    const int up_h = std::max(16, static_cast<int>(std::lround(160.0 * s)));
    const int down_h = std::max(16, static_cast<int>(std::lround(80.0 * s)));
    const int x0 = std::max(base.x, bobber.x - half_w);
    const int y0 = std::max(base.y, bobber.y - up_h);
    const int x1 = std::min(base.right(), bobber.x + half_w);
    const int y1 = std::min(base.bottom(), bobber.y + down_h);
    if ((x1 - x0) < 16 || (y1 - y0) < 16) return {};
    return Rect{x0, y0, x1 - x0, y1 - y0};
}

std::optional<BiteHit> BiteDetector::detect(const ImageView& frame,
                                            const CoordMapper& mapper,
                                            BiteDetectStats* out_stats,
                                            const Rect* override_search_roi,
                                            const BiteDetectThresholds* thresholds) {
    const BiteDetectThresholds thr = (thresholds != nullptr) ? *thresholds : BiteDetectThresholds{};
    BiteDetectStats stats{};
    auto commit_stats = [&]() {
        if (out_stats != nullptr) {
            *out_stats = stats;
        }
    };

    if (!ready() || frame.empty() || frame.channels() < 3) {
        commit_stats();
        return std::nullopt;
    }

    const double ui_scale = std::max(0.25, mapper.scale());
    ensure_ui_scale(ui_scale);

    Rect search_roi = mapper.roi("bite_search").clamped(frame.width(), frame.height());
    if (override_search_roi != nullptr && !override_search_roi->empty()) {
        const Rect ov = override_search_roi->clamped(frame.width(), frame.height());
        const int ix0 = std::max(search_roi.x, ov.x);
        const int iy0 = std::max(search_roi.y, ov.y);
        const int ix1 = std::min(search_roi.right(), ov.right());
        const int iy1 = std::min(search_roi.bottom(), ov.bottom());
        if (ix1 > ix0 && iy1 > iy0) {
            search_roi = Rect{ix0, iy0, ix1 - ix0, iy1 - iy0};
        } else {
            commit_stats();
            return std::nullopt;
        }
    }
    const ImageView crop = frame.subview(search_roi);
    const int cw = crop.width();
    const int ch = crop.height();
    if (cw < 16 || ch < 16) {
        commit_stats();
        return std::nullopt;
    }

    // 1. 半分辨率 INTER_AREA 预筛：消除单相位混叠，并直接复用在金字塔粗搜分支。
    const int hw_c = std::max(8, cw / 2);
    const int hh_c = std::max(8, ch / 2);
    const Image crop_half = resize(crop, hw_c, hh_c, InterpMode::Area);
    const double sx = static_cast<double>(cw) / static_cast<double>(hw_c);
    const double sy = static_cast<double>(ch) / static_cast<double>(hh_c);

    Image gold_half(hw_c, hh_c, 1, 0);
    int bright_cnt = 0;
    const int sc = crop_half.channels();
    for (int y = 0; y < hh_c; ++y) {
        const std::uint8_t* srow = crop_half.row(y);
        std::uint8_t* mrow = gold_half.row(y);
        for (int x = 0; x < hw_c; ++x) {
            const int b = srow[x * sc + 0];
            const int g = srow[x * sc + 1];
            const int r = srow[x * sc + 2];
            if (r >= 200 && g >= 150 && (r - b) >= 65 && (g - b) >= 35) {
                mrow[x] = 255;
                ++bright_cnt;
            }
        }
    }

    const int min_bright_px = std::max(4, static_cast<int>(std::lround(8.0 * ui_scale * ui_scale)));
    const int min_dim_px = std::max(2, static_cast<int>(std::lround(4.0 * ui_scale * ui_scale)));
    bool dim_only_mode = false;
    int min_blob_px = min_bright_px;

    if (bright_cnt < min_bright_px) {
        // 暗夜/冷海场景切暗金预筛；若暗金占半分辨率面积 > 4% 直接拒绝，避免暖暗背景爆算。
        Image dim_half(hw_c, hh_c, 1, 0);
        int dim_cnt = 0;
        for (int y = 0; y < hh_c; ++y) {
            const std::uint8_t* srow = crop_half.row(y);
            std::uint8_t* mrow = dim_half.row(y);
            for (int x = 0; x < hw_c; ++x) {
                const int b = srow[x * sc + 0];
                const int g = srow[x * sc + 1];
                const int r = srow[x * sc + 2];
                if (r >= 158 && g >= 115 && (r - b) >= 48 && (g - b) >= 22) {
                    mrow[x] = 255;
                    ++dim_cnt;
                }
            }
        }
        const int dim_area_limit = static_cast<int>(hw_c * hh_c * 0.04);
        if (dim_cnt < min_dim_px || dim_cnt > dim_area_limit) {
            commit_stats();
            return std::nullopt;
        }
        gold_half = std::move(dim_half);
        dim_only_mode = true;
        stats.used_dim_mode = true;
        min_blob_px = min_dim_px;
    }

    // 15x15 椭圆核膨胀（按 ui_scale 等比调整，1280x720 严格为 15x15）。
    const int kdim = std::max(5, (static_cast<int>(std::lround(15.0 * ui_scale)) | 1));
    const Image kernel = (kdim == 15) ? ellipse_kernel_15_ : make_ellipse_kernel(kdim, kdim);
    const Image gold_dil = dilate_binary(gold_half.view(), kernel.view(), 1);
    const auto comps = connected_components(gold_dil.view());

    const int pad = max_bite_dim_ + std::max(8, static_cast<int>(std::lround(12.0 * ui_scale)));
    struct Box {
        int x0, y0, x1, y1;
    };
    std::vector<Box> boxes;
    auto push_comp = [&](const ComponentStat& st) {
        const int x0 = std::max(0, static_cast<int>(st.x * sx) - pad);
        const int y0 = std::max(0, static_cast<int>(st.y * sy) - pad);
        const int x1 = std::min(cw, static_cast<int>((st.x + st.w) * sx) + 1 + pad);
        const int y1 = std::min(ch, static_cast<int>((st.y + st.h) * sy) + 1 + pad);
        if (x1 > x0 && y1 > y0) {
            boxes.push_back({x0, y0, x1, y1});
        }
    };

    for (const auto& st : comps) {
        const int raw_px = count_nonzero(gold_half.view(), {st.x, st.y, st.w, st.h});
        if (raw_px >= min_blob_px) {
            push_comp(st);
        }
    }
    if (boxes.empty() && dim_only_mode) {
        for (const auto& st : comps) {
            if (count_nonzero(gold_half.view(), {st.x, st.y, st.w, st.h}) > 0) {
                push_comp(st);
            }
        }
    }
    if (boxes.empty()) {
        commit_stats();
        return std::nullopt;
    }

    std::sort(boxes.begin(), boxes.end(), [](const Box& a, const Box& b) {
        return std::tie(a.x0, a.y0, a.x1, a.y1) < std::tie(b.x0, b.y0, b.x1, b.y1);
    });
    std::vector<Box> merged;
    for (const Box& bx : boxes) {
        bool placed = false;
        for (Box& mb : merged) {
            if (bx.x0 <= mb.x1 && bx.x1 >= mb.x0 && bx.y0 <= mb.y1 && bx.y1 >= mb.y0) {
                mb.x0 = std::min(mb.x0, bx.x0);
                mb.y0 = std::min(mb.y0, bx.y0);
                mb.x1 = std::max(mb.x1, bx.x1);
                mb.y1 = std::max(mb.y1, bx.y1);
                placed = true;
                break;
            }
        }
        if (!placed) {
            merged.push_back(bx);
        }
    }

    stats.candidate_boxes = static_cast<int>(merged.size());
    std::int64_t total_area = 0;
    for (const Box& mb : merged) {
        total_area += static_cast<std::int64_t>(mb.x1 - mb.x0) * static_cast<std::int64_t>(mb.y1 - mb.y0);
    }

    const double area_cap = dim_only_mode ? 0.08 : 0.20;
    const int box_cap = dim_only_mode ? 4 : 10;
    std::optional<BiteHit> best;
    if (total_area <= static_cast<std::int64_t>(cw * ch * area_cap) &&
        static_cast<int>(merged.size()) <= box_cap) {
        for (const Box& mb : merged) {
            const Rect sub{mb.x0, mb.y0, mb.x1 - mb.x0, mb.y1 - mb.y0};
            stats.searched_area_px += sub.area();
            best = match_in_crop(crop.subview(sub), search_roi.x + mb.x0, search_roi.y + mb.y0,
                                 std::move(best), dim_only_mode, false, thr);
        }
        commit_stats();
        return best;
    }

    if (dim_only_mode) {
        commit_stats();
        return std::nullopt;
    }

    // 2. 亮金大面积铺屏（阳光/日落沙滩）：严禁全分辨率全图回退！
    // 改用 0.5x 金字塔模板扫 crop_half，筛选 CC >= 0.64 的峰值做 >24px NMS，取前 4 个候选精搜。
    stats.used_pyramid_fallback = true;
    stats.used_full_frame_full_res = false;
    struct Peak {
        double score = 0.0;
        int px = 0;
        int py = 0;
    };
    std::vector<Peak> peaks;
    const double coarse_thresh = thr.cc_threshold - thr.coarse_margin;
    for (const auto& item_h : templates_half_) {
        if (hh_c < item_h.bgr.height() || hw_c < item_h.bgr.width()) {
            continue;
        }
        const MatchResult res = match_template_best(crop_half.view(), item_h.bgr.view(), MatchMethod::CCoeffNormed);
        if (res.valid && res.score >= coarse_thresh) {
            peaks.push_back({res.score,
                             static_cast<int>(std::lround(res.location.x * sx)),
                             static_cast<int>(std::lround(res.location.y * sy))});
        }
    }
    std::sort(peaks.begin(), peaks.end(), [](const Peak& a, const Peak& b) {
        return a.score > b.score;
    });

    const int nms_dist = std::max(12, static_cast<int>(std::lround(24.0 * ui_scale)));
    std::vector<Point> chosen;
    for (const Peak& pk : peaks) {
        bool far_enough = true;
        for (const Point& prev : chosen) {
            if (std::abs(pk.px - prev.x) <= nms_dist && std::abs(pk.py - prev.y) <= nms_dist) {
                far_enough = false;
                break;
            }
        }
        if (far_enough) {
            chosen.push_back({pk.px, pk.py});
            if (chosen.size() >= 4) {
                break;
            }
        }
    }

    stats.coarse_peaks = static_cast<int>(chosen.size());
    for (const Point& pt : chosen) {
        const int x0 = std::max(0, pt.x - pad);
        const int y0 = std::max(0, pt.y - pad);
        const int x1 = std::min(cw, pt.x + max_bite_dim_ + pad);
        const int y1 = std::min(ch, pt.y + max_bite_dim_ + pad);
        const Rect sub{x0, y0, x1 - x0, y1 - y0};
        stats.searched_area_px += sub.area();
        best = match_in_crop(crop.subview(sub), search_roi.x + x0, search_roi.y + y0,
                             std::move(best), false, true, thr);
    }

    commit_stats();
    return best;
}

BiteGateResult BiteDetector::evaluate_bite_gate(const ImageView& frame_bgr,
                                                const CoordMapper& mapper,
                                                std::optional<Point> bobber_hint,
                                                bool sample_cast_ring,
                                                const BiteDetectThresholds* thresholds) {
    const BiteDetectThresholds thr = (thresholds != nullptr) ? *thresholds : BiteDetectThresholds{};
    const auto t0 = std::chrono::steady_clock::now();
    BiteGateResult res{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return res;
    }

    const int w = frame_bgr.width();
    const int h = frame_bgr.height();
    const double s = std::max(0.25, mapper.scale());

    // 1. Cast button 外圈亮金脉冲环采样（最多 2 * (18 + 3*36) = 252 px）；已接入 CastButtonWatcher 时可跳过。
    if (sample_cast_ring) {
        res.gold_ring_ratio =
            sample_cast_button_gold_ring(frame_bgr, mapper, &res.sampled_pixels, thr.gold_ring_max_inner_ratio);
        res.ring_confirmed = (res.gold_ring_ratio >= thr.gold_ring_ratio_threshold);
        res.ring_triggered = (res.gold_ring_ratio >= thr.gold_ring_gate_threshold);
    }

    // 2. 紧凑浮标邻域（或无 hint 时避开 HUD 的稀疏网格）HSV 金色/高亮尖峰采样。
    // 硬性预算保证总采样像素严格 < 2,000 px。
    const int budget = std::max(0, kGateMaxSampledPixels - res.sampled_pixels);
    const Rect search_roi = mapper.roi("bite_search").clamped(w, h);
    if (budget > 0 && !search_roi.empty()) {
        int gold_hits = 0;
        int bright_hits = 0;
        int region_samples = 0;
        const int sc = frame_bgr.channels();

        if (bobber_hint.has_value()) {
            // 咬钩感叹号位于浮标正上方，窗口中心上偏 24*s，半宽/半高 96*s。
            const int half = std::max(16, static_cast<int>(std::lround(96.0 * s)));
            const int cy_shift = static_cast<int>(std::lround(bobber_hint->y - 24.0 * s));
            const Rect box = Rect{bobber_hint->x - half, cy_shift - half, half * 2, half * 2}.clamped(w, h);
            if (!box.empty()) {
                constexpr int kGrid = 36; // 36*36 = 1296 px，叠加金环 <= 1548 px < 2000 px
                const int cols = std::min(box.w, kGrid);
                const int rows = std::min(box.h, std::max(1, std::min(kGrid, budget / std::max(1, cols))));
                const double dx = static_cast<double>(box.w) / static_cast<double>(cols);
                const double dy = static_cast<double>(box.h) / static_cast<double>(rows);
                for (int r = 0; r < rows && res.sampled_pixels < kGateMaxSampledPixels; ++r) {
                    const int y = std::clamp(box.y + static_cast<int>((r + 0.5) * dy), 0, h - 1);
                    const std::uint8_t* row = frame_bgr.row(y);
                    for (int c = 0; c < cols && res.sampled_pixels < kGateMaxSampledPixels; ++c) {
                        const int x = std::clamp(box.x + static_cast<int>((c + 0.5) * dx), 0, w - 1);
                        const std::uint8_t* p = row + x * sc;
                        ++region_samples;
                        ++res.sampled_pixels;
                        if (is_gate_gold_hsv(p)) {
                            ++gold_hits;
                        } else if (p[0] >= 205 && p[1] >= 205 && p[2] >= 242) {
                            // 浮标跃起白亮水花尖峰（低饱和极亮像素）。
                            std::uint8_t hh = 0, ss = 0, vv = 0;
                            bgr_to_hsv_pixel(p[0], p[1], p[2], hh, ss, vv);
                            if (ss <= 55 && vv >= 242) {
                                ++bright_hits;
                            }
                        }
                    }
                }
            }
            if (region_samples > 0) {
                res.bobber_gold_hits = gold_hits;
                res.bobber_gold_ratio = static_cast<double>(gold_hits) / static_cast<double>(region_samples);
                res.bobber_bright_ratio = static_cast<double>(bright_hits) / static_cast<double>(region_samples);
                const bool gold_spike = (gold_hits >= 2 && res.bobber_gold_ratio <= 0.55);
                const bool bright_spike = (res.bobber_bright_ratio >= 0.008 && res.bobber_bright_ratio <= 0.45);
                res.bobber_triggered = gold_spike || bright_spike;
            }
        } else {
            // 无浮标提示时：在核心水面带 (y: 80..540, x: 80..1160 映射自 720p) 避开左下摇杆做稀疏网格采样。
            const Rect safe = mapper.safe_rect();
            const int sx0 = std::max(search_roi.x, safe.x + static_cast<int>(std::lround(80.0 * s)));
            const int sy0 = std::max(search_roi.y, safe.y + static_cast<int>(std::lround(80.0 * s)));
            const int sx1 = std::min(search_roi.right(), safe.right() - static_cast<int>(std::lround(120.0 * s)));
            const int sy1 = std::min(search_roi.bottom(), safe.bottom() - static_cast<int>(std::lround(180.0 * s)));
            const Rect band = (sx1 > sx0 && sy1 > sy0) ? Rect{sx0, sy0, sx1 - sx0, sy1 - sy0} : search_roi;

            const int joy_x = safe.x + static_cast<int>(std::lround(390.0 * s));
            const int joy_y = safe.bottom() - static_cast<int>(std::lround(315.0 * s)); // 720 - 405 = 315
            const int act_x = safe.right() - static_cast<int>(std::lround(320.0 * s)); // 1280 - 960 = 320
            const int act_y = safe.bottom() - static_cast<int>(std::lround(200.0 * s)); // 720 - 520 = 200

            // 58x28 网格剔除左下摇杆与右下动作键后约 1490 px，叠加去重双环 <= 1920 px < 2000 px。
            const int cols = std::min(band.w, 58);
            const int rows = std::min(band.h, 28);
            const double dx = static_cast<double>(band.w) / static_cast<double>(std::max(1, cols));
            const double dy = static_cast<double>(band.h) / static_cast<double>(std::max(1, rows));
            int grid_gold_hits = 0;
            for (int r = 0; r < rows && res.sampled_pixels < kGateMaxSampledPixels; ++r) {
                const int y = std::clamp(band.y + static_cast<int>((r + 0.5) * dy), 0, h - 1);
                const std::uint8_t* row = frame_bgr.row(y);
                for (int c = 0; c < cols && res.sampled_pixels < kGateMaxSampledPixels; ++c) {
                    const int x = std::clamp(band.x + static_cast<int>((c + 0.5) * dx), 0, w - 1);
                    if ((x <= joy_x && y >= joy_y) || (x >= act_x && y >= act_y)) {
                        continue;
                    }
                    ++region_samples;
                    ++res.sampled_pixels;
                    if (is_gate_gold_hsv(row + x * sc)) {
                        ++grid_gold_hits;
                        ++gold_hits;
                        // 无 bobber_hint 时对孤立命中补查 4 邻域连通暖金，过滤水面单像素反光噪点，
                        // 同时保证真实 bite_icon（即便仅落 1 个粗网格点）能稳定跨过 >= 3 门控。
                        if (gold_hits < 3 && grid_gold_hits <= 4 &&
                            res.sampled_pixels + 4 <= kGateMaxSampledPixels) {
                            static constexpr int kNb[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
                            for (const auto& d : kNb) {
                                const int nx = x + d[0];
                                const int ny = y + d[1];
                                if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
                                ++res.sampled_pixels;
                                if (is_gate_gold_hsv(frame_bgr.row(ny) + nx * sc)) {
                                    ++gold_hits;
                                }
                            }
                        }
                    }
                }
            }
            if (region_samples > 0) {
                res.bobber_gold_hits = gold_hits;
                res.bobber_gold_ratio = static_cast<double>(grid_gold_hits) / static_cast<double>(region_samples);
                // 满屏亮金沙滩 (> 0.40) 不每帧拉起高频精搜，交给 safety refine 走 0.5x 金字塔；
                // 要求 gold_hits >= 3 防止单点反光高频误拉起全水区模板匹配。
                res.bobber_triggered = (gold_hits >= 3 && res.bobber_gold_ratio <= 0.40);
            }
        }
    }

    res.triggered = res.ring_triggered || res.bobber_triggered;
    const auto t1 = std::chrono::steady_clock::now();
    res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return res;
}

double BiteDetector::cast_button_gold_ring_ratio(const ImageView& frame_bgr,
                                                 const CoordMapper& mapper,
                                                 double max_inner_ratio) {
    return sample_cast_button_gold_ring(frame_bgr, mapper, nullptr, max_inner_ratio);
}

bool BiteDetector::detect_cast_button_gold_ring(const ImageView& frame_bgr,
                                                const CoordMapper& mapper,
                                                const BiteDetectThresholds* thresholds) {
    const BiteDetectThresholds thr = (thresholds != nullptr) ? *thresholds : BiteDetectThresholds{};
    return cast_button_gold_ring_ratio(frame_bgr, mapper, thr.gold_ring_max_inner_ratio) >=
           thr.gold_ring_ratio_threshold;
}

CastButtonWatcher::CastButtonWatcher(CastButtonWatchConfig cfg) : cfg_(cfg) {}

void CastButtonWatcher::reset() {
    initialized_ = false;
    baseline_ready_ = false;
    start_s_ = 0.0;
    stable_streak_ = 0;
    tier2_streak_ = 0;
    for (auto& lut : luts_) {
        lut.base_ring_ratio = 0.0;
        lut.base_wave_ratio = 0.0;
        lut.base_env_luma = 0;
    }
}

int CastButtonWatcher::lut_pixel_count() const {
    return luts_.empty() ? 0 : luts_.front().total_pixels;
}

void CastButtonWatcher::ensure_luts(const ImageView& frame_bgr, const CoordMapper& mapper) {
    const double s = std::max(0.25, mapper.scale());
    const LutKey key{
        frame_bgr.width(),
        frame_bgr.height(),
        static_cast<std::size_t>(std::max(0, frame_bgr.stride())),
        frame_bgr.channels(),
        static_cast<int>(std::lround(s * 1000.0)),
        static_cast<int>(std::lround(mapper.vertical_scale() * 1000.0)),
        mapper.cast_stick_center(),
        mapper.point("cast_button"),
    };
    if (key == lut_key_ && !luts_.empty()) {
        return;
    }
    lut_key_ = key;
    luts_.clear();
    initialized_ = false;
    baseline_ready_ = false;
    start_s_ = 0.0;
    stable_streak_ = 0;
    tier2_streak_ = 0;

    const int w = frame_bgr.width();
    const int h = frame_bgr.height();
    const std::size_t stride = frame_bgr.stride();
    const std::size_t ch = static_cast<std::size_t>(frame_bgr.channels());
    const auto centers = resolve_cast_button_centers(mapper, /*include_cast_button_fallback=*/false);

    constexpr std::array<double, kRingBandCount> kRingRadii720 = {60.0, 66.0, 72.0, 78.0, 84.0};
    constexpr std::array<double, kWaveBandCount> kWaveRadii720 = {96.0, 102.0, 108.0};

    auto append_ring = [&](std::vector<LutSample>& dst, int cx, int cy, double rad_px, int count) {
        dst.reserve(static_cast<std::size_t>(count));
        for (int i = 0; i < count; ++i) {
            const double ang = (2.0 * kPi * i) / static_cast<double>(count);
            const int x = static_cast<int>(std::lround(cx + rad_px * std::cos(ang)));
            const int y = static_cast<int>(std::lround(cy + rad_px * std::sin(ang)));
            if (x < 0 || x >= w || y < 0 || y >= h) continue;
            const std::uint8_t quad = static_cast<std::uint8_t>((i * 4) / count) & 3u;
            dst.push_back({static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x) * ch, quad});
        }
    };

    luts_.reserve(centers.size());
    for (const auto& c : centers) {
        CenterLut lut{};
        lut.cx = c.cx;
        lut.cy = c.cy;

        // 中心 + r=16*s 12 点 = 13 点渔轮白心守卫（r <= 32*s）。
        if (c.cx >= 0 && c.cx < w && c.cy >= 0 && c.cy < h) {
            lut.spool_pts.push_back(
                {static_cast<std::size_t>(c.cy) * stride + static_cast<std::size_t>(c.cx) * ch, 0});
        }
        append_ring(lut.spool_pts, c.cx, c.cy, 16.0 * s, kSpoolCorePts - 1);
        append_ring(lut.inner_pts, c.cx, c.cy, 38.0 * s, kInnerGuardPts);

        std::size_t ring_total = 0;
        for (int bi = 0; bi < kRingBandCount; ++bi) {
            append_ring(lut.ring_bands[static_cast<std::size_t>(bi)],
                        c.cx, c.cy, kRingRadii720[static_cast<std::size_t>(bi)] * s, kRingPtsPerBand);
            ring_total += lut.ring_bands[static_cast<std::size_t>(bi)].size();
        }
        std::size_t wave_total = 0;
        for (int wi = 0; wi < kWaveBandCount; ++wi) {
            append_ring(lut.wave_bands[static_cast<std::size_t>(wi)],
                        c.cx, c.cy, kWaveRadii720[static_cast<std::size_t>(wi)] * s, kWavePtsPerBand);
            wave_total += lut.wave_bands[static_cast<std::size_t>(wi)].size();
        }
        append_ring(lut.env_pts, c.cx, c.cy, 114.0 * s, kEnvRefPts);

        lut.prev_ring_bgr.assign(ring_total * 3u, 0);
        lut.base_ring_bgr.assign(ring_total * 3u, 0);
        lut.prev_wave_bgr.assign(wave_total * 3u, 0);
        lut.base_wave_bgr.assign(wave_total * 3u, 0);
        lut.prev_env_bgr.assign(lut.env_pts.size() * 3u, 0);
        lut.total_pixels = static_cast<int>(lut.spool_pts.size() + lut.inner_pts.size() +
                                            ring_total + wave_total + lut.env_pts.size());
        luts_.push_back(std::move(lut));
    }
}

CastButtonWatchResult CastButtonWatcher::step(const ImageView& frame_bgr,
                                              const CoordMapper& mapper,
                                              double now_s) {
    const auto t0 = std::chrono::steady_clock::now();
    CastButtonWatchResult out{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return out;
    }

    ensure_luts(frame_bgr, mapper);
    if (luts_.empty()) {
        return out;
    }

    const bool first_frame = !initialized_;
    if (first_frame) {
        initialized_ = true;
        start_s_ = now_s;
    }
    const double elapsed = std::max(0.0, now_s - start_s_);
    const std::uint8_t* data = frame_bgr.data();

    struct CenterEval {
        bool valid = false;
        bool rejected_spool = false;
        bool rejected_inner = false;
        double ring_ratio = 0.0;
        double wave_ratio = 0.0;
        double ring_delta_ratio = 0.0;
        double wave_delta_ratio = 0.0;
        double inner_gold_ratio = 0.0;
        double spool_white_ratio = 0.0;
        double env_warm_ratio = 0.0;
        double env_frame_l1 = 0.0;
        double frame_l1 = 0.0;
        int env_luma = 0;
        int env_dluma = 0;
        int ring_quads = 0;
        int wave_quads = 0;
        int ring_delta_quads = 0;
        int wave_delta_quads = 0;
        double base_ring_ratio = 0.0;
    };

    std::vector<CenterEval> evals(luts_.size());
    double max_frame_l1 = 0.0;
    bool any_clean_ring_activity = false;

    for (std::size_t li = 0; li < luts_.size(); ++li) {
        CenterLut& lut = luts_[li];
        CenterEval& ev = evals[li];
        ev.valid = true;
        ev.base_ring_ratio = lut.base_ring_ratio;
        out.sampled_pixels += lut.total_pixels;

        // 1. 收线白色渔轮核心守卫。
        int spool_hits = 0;
        for (const auto& sp : lut.spool_pts) {
            if (is_spool_white_bgr(data + sp.byte_offset)) ++spool_hits;
        }
        ev.spool_white_ratio = lut.spool_pts.empty()
                                   ? 0.0
                                   : static_cast<double>(spool_hits) / static_cast<double>(lut.spool_pts.size());
        ev.rejected_spool = (ev.spool_white_ratio >= cfg_.spool_white_reject_ratio);

        // 2. 内圆守卫环 r=38*s 排错（防满屏金色沙滩或实心黄钮）。
        int inner_hits = 0;
        for (const auto& ip : lut.inner_pts) {
            if (is_warm_ring_or_wave_bgr(data + ip.byte_offset)) ++inner_hits;
        }
        ev.inner_gold_ratio = lut.inner_pts.empty()
                                  ? 1.0
                                  : static_cast<double>(inner_hits) / static_cast<double>(lut.inner_pts.size());
        ev.rejected_inner = (ev.inner_gold_ratio > cfg_.max_inner_ratio);

        // 3. 背景参照外环 B_env (r=114*s)：监测全局曝光漂移、整体场景暖黄与镜头平移。
        int env_luma_sum = 0;
        int env_warm_hits = 0;
        int env_l1_sum = 0;
        for (std::size_t i = 0; i < lut.env_pts.size(); ++i) {
            const std::uint8_t* p = data + lut.env_pts[i].byte_offset;
            env_luma_sum += fast_luma_bgr(p);
            if (is_warm_ring_or_wave_bgr(p)) ++env_warm_hits;
            const std::size_t o = i * 3u;
            if (!first_frame) {
                env_l1_sum += std::abs(static_cast<int>(p[0]) - static_cast<int>(lut.prev_env_bgr[o + 0])) +
                              std::abs(static_cast<int>(p[1]) - static_cast<int>(lut.prev_env_bgr[o + 1])) +
                              std::abs(static_cast<int>(p[2]) - static_cast<int>(lut.prev_env_bgr[o + 2]));
            }
            lut.prev_env_bgr[o + 0] = p[0];
            lut.prev_env_bgr[o + 1] = p[1];
            lut.prev_env_bgr[o + 2] = p[2];
        }
        if (!lut.env_pts.empty()) {
            ev.env_luma = env_luma_sum / static_cast<int>(lut.env_pts.size());
            ev.env_warm_ratio = static_cast<double>(env_warm_hits) / static_cast<double>(lut.env_pts.size());
            if (!first_frame) {
                ev.env_frame_l1 = static_cast<double>(env_l1_sum) / static_cast<double>(lut.env_pts.size() * 3u);
            }
        }
        ev.env_dluma = baseline_ready_ ? (ev.env_luma - lut.base_env_luma) : 0;
        const int pos_env_dluma = std::max(0, ev.env_dluma);

        // 4. 主金环带 B_ring（5 圈 x 32 点）与外扩黄波带 B_wave（3 圈 x 28 点），全程零浮点像素判据。
        int l1_sum = 0;
        int l1_cnt = 0;
        std::size_t r_cursor = 0;
        for (int bi = 0; bi < kRingBandCount; ++bi) {
            const auto& band = lut.ring_bands[static_cast<std::size_t>(bi)];
            int warm_hits = 0;
            int delta_hits = 0;
            int q_warm[4] = {0, 0, 0, 0};
            int q_delta[4] = {0, 0, 0, 0};
            for (const auto& sp : band) {
                const std::uint8_t* p = data + sp.byte_offset;
                const int b = p[0], g = p[1], r = p[2];
                if (is_warm_ring_or_wave_bgr(p)) {
                    ++warm_hits;
                    ++q_warm[sp.quadrant];
                }
                const std::size_t o = r_cursor * 3u;
                if (baseline_ready_) {
                    const int raw_db = b - static_cast<int>(lut.base_ring_bgr[o + 0]);
                    const int raw_dg = g - static_cast<int>(lut.base_ring_bgr[o + 1]);
                    const int raw_dr = r - static_cast<int>(lut.base_ring_bgr[o + 2]);
                    const int comp_dr = raw_dr - pos_env_dluma;
                    const int comp_dg = raw_dg - pos_env_dluma;
                    const int d_chroma = ((raw_dr + raw_dg) >> 1) - raw_db;
                    if (comp_dr >= 35 && comp_dg >= 35 && d_chroma >= 30) {
                        ++delta_hits;
                        ++q_delta[sp.quadrant];
                    }
                }
                if (!first_frame) {
                    l1_sum += std::abs(b - static_cast<int>(lut.prev_ring_bgr[o + 0])) +
                              std::abs(g - static_cast<int>(lut.prev_ring_bgr[o + 1])) +
                              std::abs(r - static_cast<int>(lut.prev_ring_bgr[o + 2]));
                    ++l1_cnt;
                }
                lut.prev_ring_bgr[o + 0] = p[0];
                lut.prev_ring_bgr[o + 1] = p[1];
                lut.prev_ring_bgr[o + 2] = p[2];
                ++r_cursor;
            }
            if (!band.empty()) {
                const double ratio = static_cast<double>(warm_hits) / static_cast<double>(band.size());
                int quads = 0;
                for (int q = 0; q < 4; ++q) {
                    if (q_warm[q] >= 2) ++quads;
                }
                if (ratio > ev.ring_ratio || (std::abs(ratio - ev.ring_ratio) <= 1e-6 && quads > ev.ring_quads)) {
                    ev.ring_ratio = ratio;
                    ev.ring_quads = quads;
                }
                if (baseline_ready_) {
                    const double dratio = static_cast<double>(delta_hits) / static_cast<double>(band.size());
                    int dquads = 0;
                    for (int q = 0; q < 4; ++q) {
                        if (q_delta[q] >= 2) ++dquads;
                    }
                    if (dratio > ev.ring_delta_ratio ||
                        (std::abs(dratio - ev.ring_delta_ratio) <= 1e-6 && dquads > ev.ring_delta_quads)) {
                        ev.ring_delta_ratio = dratio;
                        ev.ring_delta_quads = dquads;
                    }
                }
            }
        }

        std::size_t w_cursor = 0;
        for (int wi = 0; wi < kWaveBandCount; ++wi) {
            const auto& band = lut.wave_bands[static_cast<std::size_t>(wi)];
            int warm_hits = 0;
            int delta_hits = 0;
            int q_warm[4] = {0, 0, 0, 0};
            int q_delta[4] = {0, 0, 0, 0};
            for (const auto& sp : band) {
                const std::uint8_t* p = data + sp.byte_offset;
                const int b = p[0], g = p[1], r = p[2];
                if (is_warm_ring_or_wave_bgr(p)) {
                    ++warm_hits;
                    ++q_warm[sp.quadrant];
                }
                const std::size_t o = w_cursor * 3u;
                if (baseline_ready_) {
                    const int raw_db = b - static_cast<int>(lut.base_wave_bgr[o + 0]);
                    const int raw_dg = g - static_cast<int>(lut.base_wave_bgr[o + 1]);
                    const int raw_dr = r - static_cast<int>(lut.base_wave_bgr[o + 2]);
                    const int comp_dr = raw_dr - pos_env_dluma;
                    const int comp_dg = raw_dg - pos_env_dluma;
                    const int d_chroma = ((raw_dr + raw_dg) >> 1) - raw_db;
                    if (comp_dr >= 35 && comp_dg >= 35 && d_chroma >= 30) {
                        ++delta_hits;
                        ++q_delta[sp.quadrant];
                    }
                }
                if (!first_frame) {
                    l1_sum += std::abs(b - static_cast<int>(lut.prev_wave_bgr[o + 0])) +
                              std::abs(g - static_cast<int>(lut.prev_wave_bgr[o + 1])) +
                              std::abs(r - static_cast<int>(lut.prev_wave_bgr[o + 2]));
                    ++l1_cnt;
                }
                lut.prev_wave_bgr[o + 0] = p[0];
                lut.prev_wave_bgr[o + 1] = p[1];
                lut.prev_wave_bgr[o + 2] = p[2];
                ++w_cursor;
            }
            if (!band.empty()) {
                const double ratio = static_cast<double>(warm_hits) / static_cast<double>(band.size());
                int quads = 0;
                for (int q = 0; q < 4; ++q) {
                    if (q_warm[q] >= 2) ++quads;
                }
                if (ratio > ev.wave_ratio || (std::abs(ratio - ev.wave_ratio) <= 1e-6 && quads > ev.wave_quads)) {
                    ev.wave_ratio = ratio;
                    ev.wave_quads = quads;
                }
                if (baseline_ready_) {
                    const double dratio = static_cast<double>(delta_hits) / static_cast<double>(band.size());
                    int dquads = 0;
                    for (int q = 0; q < 4; ++q) {
                        if (q_delta[q] >= 2) ++dquads;
                    }
                    if (dratio > ev.wave_delta_ratio ||
                        (std::abs(dratio - ev.wave_delta_ratio) <= 1e-6 && dquads > ev.wave_delta_quads)) {
                        ev.wave_delta_ratio = dratio;
                        ev.wave_delta_quads = dquads;
                    }
                }
            }
        }

        if (l1_cnt > 0) {
            ev.frame_l1 = static_cast<double>(l1_sum) / static_cast<double>(l1_cnt * 3);
            max_frame_l1 = std::max(max_frame_l1, ev.frame_l1);
        }
        if (!ev.rejected_spool && !ev.rejected_inner &&
            ev.env_warm_ratio < cfg_.env_warm_static_block_ratio &&
            ((ev.ring_ratio >= cfg_.tier2_min_ratio && ev.ring_quads == 4) ||
             (ev.wave_ratio >= cfg_.wave_min_ratio && ev.wave_quads == 4))) {
            any_clean_ring_activity = true;
        }
    }

    // 5. 动态基线锁存：跳过头 120ms 抛竿过渡窗（且按钮连续稳定 L1 <= 12），不在真咬钩脉冲帧上锁入污染基线。
    if (!baseline_ready_ && !first_frame) {
        if (max_frame_l1 <= cfg_.baseline_stable_l1_max) {
            ++stable_streak_;
        } else {
            stable_streak_ = 0;
        }
        const bool settled =
            (elapsed >= cfg_.baseline_settle_min_s && max_frame_l1 <= cfg_.baseline_stable_l1_max) ||
            (stable_streak_ >= cfg_.baseline_stable_frames && elapsed >= cfg_.baseline_settle_min_s) ||
            (elapsed >= 0.25 && !any_clean_ring_activity);
        if (settled && !any_clean_ring_activity) {
            for (std::size_t li = 0; li < luts_.size(); ++li) {
                luts_[li].base_ring_bgr = luts_[li].prev_ring_bgr;
                luts_[li].base_wave_bgr = luts_[li].prev_wave_bgr;
                luts_[li].base_ring_ratio = evals[li].ring_ratio;
                luts_[li].base_wave_ratio = evals[li].wave_ratio;
                luts_[li].base_env_luma = evals[li].env_luma;
                evals[li].base_ring_ratio = luts_[li].base_ring_ratio;
            }
            baseline_ready_ = true;
        }
    }

    // 6. 跨候选圆心取最优非拒绝结果并按双挡规则分级（Tier 1 1 帧直通 / Tier 2 2 帧确认）。
    int best_idx = -1;
    bool best_tier1 = false;
    bool best_tier2 = false;
    double best_rank = -1.0;

    const bool in_transient = (elapsed < cfg_.baseline_settle_min_s) || (!baseline_ready_);

    for (std::size_t li = 0; li < evals.size(); ++li) {
        const auto& ev = evals[li];
        if (ev.rejected_spool || ev.rejected_inner) continue;

        // 只有闭合 4 象限完整金环才允许触发：
        // - 静态基线通道：要求外围环境非暖色且金环占比明显高于外围背景（>= env + 0.22）；
        // - 动态增量通道（金色沙滩背景上真咬钩脉冲）：要求正暖跃迁本身也覆盖全 4 象限（delta_quads == 4）。
        const bool base_ring_clean =
            baseline_ready_
                ? (ev.base_ring_ratio < cfg_.base_clean_ring_max &&
                   ev.env_warm_ratio < cfg_.env_warm_static_block_ratio &&
                   ev.ring_ratio >= ev.env_warm_ratio + 0.22)
                : (ev.env_warm_ratio < cfg_.env_warm_static_block_ratio &&
                   ev.ring_ratio >= ev.env_warm_ratio + 0.22);
        const bool ring_delta_ok =
            baseline_ready_ && (ev.ring_delta_ratio >= cfg_.delta_warm_min_ratio) && (ev.ring_delta_quads == 4);
        const bool wave_delta_ok =
            baseline_ready_
                ? ((ev.wave_delta_ratio >= cfg_.wave_delta_warm_min_ratio) && (ev.wave_delta_quads == 4))
                : (ev.env_warm_ratio < cfg_.env_warm_static_block_ratio &&
                   ev.wave_ratio >= ev.env_warm_ratio + 0.22);
        const bool env_jump = (ev.env_frame_l1 > cfg_.env_shift_l1_threshold);

        bool is_t1 = false;
        if (!in_transient) {
            is_t1 = (ev.ring_ratio >= cfg_.tier1_min_ratio) &&
                    (ev.ring_quads == 4) &&
                    (ev.inner_gold_ratio <= cfg_.tier1_max_inner_ratio) &&
                    (base_ring_clean || ring_delta_ok);
        } else {
            // 过渡窗内仅允许全 4 象限高饱和满环且周围非暖沙滩直通，杜绝松手单帧瞬态误提竿。
            is_t1 = (ev.ring_ratio >= cfg_.tier1_transient_full_ratio) &&
                    (ev.ring_quads == 4) &&
                    (ev.inner_gold_ratio <= cfg_.tier1_max_inner_ratio) &&
                    (ev.env_warm_ratio < cfg_.env_warm_static_block_ratio) &&
                    (ev.ring_ratio >= ev.env_warm_ratio + 0.25);
        }
        // 镜头/场景剧烈平移且缺乏相对基线正暖跃迁时，强降为 Tier 2 双帧确认，避免奔跑转镜单帧误提。
        if (env_jump && !ring_delta_ok) {
            is_t1 = false;
        }

        const bool ring_t2 = (ev.ring_ratio >= cfg_.tier2_min_ratio) &&
                             (ev.ring_quads == 4) &&
                             (ev.inner_gold_ratio <= cfg_.max_inner_ratio) &&
                             (base_ring_clean || ring_delta_ok);
        const bool wave_t2 = (ev.wave_ratio >= cfg_.wave_min_ratio) &&
                             (ev.wave_quads == 4) &&
                             (ev.inner_gold_ratio <= cfg_.max_inner_ratio) &&
                             wave_delta_ok;
        const bool is_t2 = !is_t1 && (ring_t2 || wave_t2);

        const double rank = (is_t1 ? 4.0 : (is_t2 ? 2.0 : 0.0)) +
                            std::max(ev.ring_ratio, ev.wave_ratio);
        if (rank > best_rank) {
            best_rank = rank;
            best_idx = static_cast<int>(li);
            best_tier1 = is_t1;
            best_tier2 = is_t2;
        }
    }

    out.baseline_ready = baseline_ready_;
    if (best_idx < 0) {
        // 全部候选中心均被内圈金或渔轮白心拒绝。
        tier2_streak_ = 0;
        const auto& ev = evals.front();
        out.rejected_by_spool = ev.rejected_spool;
        out.rejected_by_inner = ev.rejected_inner;
        out.ring_ratio = ev.ring_ratio;
        out.wave_ratio = ev.wave_ratio;
        out.delta_warm_ratio = std::max(ev.ring_delta_ratio, ev.wave_delta_ratio);
        out.inner_gold_ratio = ev.inner_gold_ratio;
        out.spool_white_ratio = ev.spool_white_ratio;
        out.env_warm_ratio = ev.env_warm_ratio;
        out.env_delta_luma = static_cast<double>(ev.env_dluma);
        out.ring_quadrants = ev.ring_quads;
        out.wave_quadrants = ev.wave_quads;
    } else {
        const auto& ev = evals[static_cast<std::size_t>(best_idx)];
        out.ring_ratio = ev.ring_ratio;
        out.wave_ratio = ev.wave_ratio;
        out.delta_warm_ratio = std::max(ev.ring_delta_ratio, ev.wave_delta_ratio);
        out.inner_gold_ratio = ev.inner_gold_ratio;
        out.spool_white_ratio = ev.spool_white_ratio;
        out.env_warm_ratio = ev.env_warm_ratio;
        out.env_delta_luma = static_cast<double>(ev.env_dluma);
        out.ring_quadrants = ev.ring_quads;
        out.wave_quadrants = ev.wave_quads;

        if (best_tier1) {
            tier2_streak_ = 0;
            out.tier = CastButtonWatchTier::Tier1Instant;
            out.candidate = true;
            out.triggered = true;
        } else if (best_tier2) {
            ++tier2_streak_;
            out.candidate = true;
            if (tier2_streak_ >= std::max(1, cfg_.tier2_confirm_frames)) {
                out.tier = CastButtonWatchTier::Tier2Confirmed;
                out.triggered = true;
            } else {
                out.tier = CastButtonWatchTier::Tier2Pending;
                out.triggered = false;
            }
        } else {
            tier2_streak_ = 0;
            out.tier = CastButtonWatchTier::None;
            out.candidate = false;
            out.triggered = false;
        }
    }

    const auto t1 = std::chrono::steady_clock::now();
    out.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return out;
}

} // namespace petit
