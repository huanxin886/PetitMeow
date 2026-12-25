#include "petit/bite_detector.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <tuple>
#include <utility>
#include <vector>

#include "petit/image.hpp"
#include "petit/png_loader.hpp"

namespace petit {

namespace {

inline int fast_luma_bgr(int b, int g, int r) noexcept {
    return (r * 77 + g * 150 + b * 29) >> 8;
}

// 亮金外环 (218,169,50) 与淡黄内圆 (243,213,104) / 720p 模板 (208,181,92) 统一亮金判据。
inline bool is_bright_bite_gold_bgr(int b, int g, int r) noexcept {
    return r >= 198 && g >= 150 && (r - b) >= 62 && (g - b) >= 34 && (r - g) <= 78 && (g - r) <= 20;
}

// 暗夜/阴影场景低亮暖金判据（覆盖 brightness=0.76 暗金渐入态）。
inline bool is_dim_bite_gold_bgr(int b, int g, int r) noexcept {
    return r >= 142 && g >= 105 && (r - b) >= 44 && (g - b) >= 20 && (r - g) <= 72 && (g - r) <= 20;
}

// 水花/反光轻度冲淡后的浅黄气泡包络判据（用于边缘水花形态二次校验，排除中性灰白与青绿水面）。
inline bool is_glare_washed_gold_bgr(int b, int g, int r) noexcept {
    return r >= 205 && g >= 180 && (r - b) >= 34 && (g - b) >= 20 && (r - g) <= 55 && (g - r) <= 18;
}

// 水花/镜面强反光遮挡像素判据（纯白/亮青白水花；淡黄气泡 B≈104 远低于 205 不会被误标为水花）。
inline bool is_water_splash_glare_bgr(int b, int g, int r) noexcept {
    const int pmin = std::min({b, g, r});
    const int pmax = std::max({b, g, r});
    if (pmin >= 205 && (pmax - pmin) <= 45) {
        return true;
    }
    return b >= 210 && g >= 215 && r >= 200 && (b - r) >= -15 && (pmax - pmin) <= 60;
}

// 气泡内部深棕鱼钩像素判据（实测鱼钩 RGB=(109,88,59)，R-B=+50、R-G=+21；
// 即使 0.55x 暗夜仍有 R-B=+28、R-G=+12；严格排除任务方向信标 beacon_bullseye 的中性炭灰圆心 RGB=(71,69,64)，R-B=5..7）。
inline bool is_dark_hook_core_bgr(int b, int g, int r) noexcept {
    const int luma = fast_luma_bgr(b, g, r);
    return luma < 165 && (r - b) >= 16 && (r - g) >= 4;
}

// 任务方向信标（beacon_bullseye）中性炭灰圆心判据：暗灰且无明显暖棕偏红特征。
inline bool is_neutral_charcoal_bgr(int b, int g, int r) noexcept {
    const int luma = fast_luma_bgr(b, g, r);
    return luma >= 25 && luma <= 115 && std::abs(r - b) <= 12 && std::abs(g - b) <= 12;
}

// 四角 HUD 排除区（左上任务/手机区、右上菜单区、左下摇杆区、右下抛竿/动作键区；720p 基准缩放）。
// 鱼钩咬钩气泡仅出现在水面落点上方，绝不会落于屏幕四角 HUD 控件内。
inline bool is_in_hud_corner_exclusion(int fx, int fy, const CoordMapper& mapper) noexcept {
    const Rect safe = mapper.safe_rect();
    if (safe.empty()) return false;
    const double sx = static_cast<double>(safe.w) / 1280.0;
    const double sy = static_cast<double>(safe.h) / 720.0;
    const int tl_x1 = safe.x + static_cast<int>(std::lround(230.0 * sx));
    const int tl_y1 = safe.y + static_cast<int>(std::lround(145.0 * sy));
    if (fx < tl_x1 && fy < tl_y1) return true;
    const int tr_x0 = safe.right() - static_cast<int>(std::lround(250.0 * sx));
    const int tr_y1 = safe.y + static_cast<int>(std::lround(125.0 * sy));
    if (fx >= tr_x0 && fy < tr_y1) return true;
    const int bl_x1 = safe.x + static_cast<int>(std::lround(260.0 * sx));
    const int bl_y0 = safe.bottom() - static_cast<int>(std::lround(220.0 * sy));
    if (fx < bl_x1 && fy >= bl_y0) return true;
    const int br_x0 = safe.right() - static_cast<int>(std::lround(270.0 * sx));
    const int br_y0 = safe.bottom() - static_cast<int>(std::lround(240.0 * sy));
    if (fx >= br_x0 && fy >= br_y0) return true;
    return false;
}

struct GridBlob {
    int gx0 = 0;
    int gy0 = 0;
    int gx1 = 0;
    int gy1 = 0;
    int cells = 0;
};

// 在极小跳采样网格（~373x207）上执行 4-邻域连通域提取，耗时 < 0.15ms。
std::vector<GridBlob> extract_grid_blobs(const std::vector<std::uint8_t>& grid,
                                         int gw,
                                         int gh,
                                         std::uint8_t min_val,
                                         int min_cells) {
    std::vector<std::uint8_t> visited(static_cast<std::size_t>(gw) * static_cast<std::size_t>(gh), 0);
    std::vector<int> stack;
    stack.reserve(256);
    std::vector<GridBlob> out;
    out.reserve(32);

    for (int gy = 0; gy < gh; ++gy) {
        const std::size_t row_off = static_cast<std::size_t>(gy) * static_cast<std::size_t>(gw);
        for (int gx = 0; gx < gw; ++gx) {
            const std::size_t idx = row_off + static_cast<std::size_t>(gx);
            if (visited[idx] || grid[idx] < min_val) {
                continue;
            }
            visited[idx] = 1;
            stack.clear();
            stack.push_back(static_cast<int>(idx));
            GridBlob b{gx, gy, gx, gy, 0};
            while (!stack.empty()) {
                const int cur = stack.back();
                stack.pop_back();
                const int cx = cur % gw;
                const int cy = cur / gw;
                ++b.cells;
                if (cx < b.gx0) b.gx0 = cx;
                if (cx > b.gx1) b.gx1 = cx;
                if (cy < b.gy0) b.gy0 = cy;
                if (cy > b.gy1) b.gy1 = cy;

                const auto try_push = [&](int nx, int ny) {
                    if (nx < 0 || nx >= gw || ny < 0 || ny >= gh) return;
                    const std::size_t nidx =
                        static_cast<std::size_t>(ny) * static_cast<std::size_t>(gw) + static_cast<std::size_t>(nx);
                    if (!visited[nidx] && grid[nidx] >= min_val) {
                        visited[nidx] = 1;
                        stack.push_back(static_cast<int>(nidx));
                    }
                };
                try_push(cx - 1, cy);
                try_push(cx + 1, cy);
                try_push(cx, cy - 1);
                try_push(cx, cy + 1);
            }
            if (b.cells >= min_cells) {
                out.push_back(b);
            }
        }
    }
    return out;
}

// 5x5 内部结构快筛（仅读 25 个像素，耗时 ~1us）：
// 真实咬钩气泡/模板内部必含暖棕深色鱼钩核与亮黄底衬；
// 纯色沙块/反光光斑（暗像素为 0）与任务方向信标（中性炭灰圆心 + 0 暖棕钩核）在此直接拦截免进模板匹配。
bool has_dark_hook_interior_structure(const ImageView& crop, int x0, int y0, int x1, int y1) noexcept {
    const int bw = x1 - x0;
    const int bh = y1 - y0;
    if (bw < 8 || bh < 8) return false;
    const int sc = crop.channels();
    int warm_dark_hits = 0;
    int neutral_charcoal_hits = 0;
    int min_luma = 255;
    int max_luma = 0;
    for (int iy = 0; iy < 5; ++iy) {
        const int py = std::clamp(y0 + ((iy + 1) * bh) / 6, 0, crop.height() - 1);
        const std::uint8_t* row = crop.row(py);
        for (int ix = 0; ix < 5; ++ix) {
            const int px = std::clamp(x0 + ((ix + 1) * bw) / 6, 0, crop.width() - 1);
            const int b = row[px * sc + 0];
            const int g = row[px * sc + 1];
            const int r = row[px * sc + 2];
            const int luma = fast_luma_bgr(b, g, r);
            if (luma < min_luma) min_luma = luma;
            if (luma > max_luma) max_luma = luma;
            if (is_dark_hook_core_bgr(b, g, r)) {
                ++warm_dark_hits;
            } else if (is_neutral_charcoal_bgr(b, g, r)) {
                ++neutral_charcoal_hits;
            }
        }
    }
    if (warm_dark_hits < 1 || (max_luma - min_luma) < 35) {
        return false;
    }
    if (neutral_charcoal_hits >= 2 && neutral_charcoal_hits > warm_dark_hits * 2) {
        return false;
    }
    return true;
}

// 边缘水花/反光下近阈值候选形态 + 抗水花掩膜相关性二次校验（仅处理单个紧凑模板块 ~26x34，耗时 <20us）：
// 1. 对齐水滴包络 + 暖棕钩核比例约束（warm_hook ∈ [0.08, 0.58]，gold >= 0.36，中段紧凑填充 >= 0.65）；
// 2. 严格拦截任务信标（中性炭灰占比 <= 8% 且暖棕钩核远超炭灰）与纯亮沙/水光（无暖棕钩核）；
// 3. 若存在局部亮白水花遮挡，仅在未遮挡像素上计算三通道 CCoeffNormed 恢复鱼钩轮廓匹配，严防虫/钳图标误报；
// 4. 若无明显水花（如泛白反光或音频放宽近阈值），要求更高模板底分及与模板暖棕鱼钩核的空间重叠。
bool verify_hook_morphology_and_glare_cc(const ImageView& patch,
                                         const ImageView& tpl_bgr,
                                         bool from_dim,
                                         double raw_cc,
                                         double raw_sq,
                                         const BiteDetectThresholds& thr,
                                         double& out_effective_cc) noexcept {
    const int w = patch.width();
    const int h = patch.height();
    if (w < 8 || h < 8 || tpl_bgr.width() != w || tpl_bgr.height() != h ||
        patch.channels() < 3 || tpl_bgr.channels() < 3) {
        return false;
    }

    const int sc = patch.channels();
    const int tc = tpl_bgr.channels();
    const int total_px = w * h;
    const int mid_y0 = (h * 18) / 100;
    const int mid_y1 = std::max(mid_y0 + 1, (h * 78) / 100);

    int unmasked_px = 0;
    int splash_px = 0;
    int warm_hook_px = 0;
    int gold_px = 0;
    int charcoal_px = 0;
    int mid_total_px = 0;
    int mid_fg_px = 0;
    int tpl_hook_unmasked_px = 0;
    int patch_hook_unmasked_px = 0;
    int hook_overlap_px = 0;

    std::uint64_t sum_p[3] = {0, 0, 0};
    std::uint64_t sum_t[3] = {0, 0, 0};
    std::uint64_t sq_p[3] = {0, 0, 0};
    std::uint64_t sq_t[3] = {0, 0, 0};
    std::uint64_t dot[3] = {0, 0, 0};

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* prow = patch.row(y);
        const std::uint8_t* trow = tpl_bgr.row(y);
        const bool in_mid = (y >= mid_y0 && y < mid_y1);
        for (int x = 0; x < w; ++x) {
            const int pb = prow[x * sc + 0];
            const int pg = prow[x * sc + 1];
            const int pr = prow[x * sc + 2];
            const int tb = trow[x * tc + 0];
            const int tg = trow[x * tc + 1];
            const int tr = trow[x * tc + 2];

            const bool is_splash = is_water_splash_glare_bgr(pb, pg, pr);
            const bool is_warm = !is_splash && is_dark_hook_core_bgr(pb, pg, pr);
            const bool is_gold = !is_splash && !is_warm &&
                                 (is_bright_bite_gold_bgr(pb, pg, pr) ||
                                  (from_dim && is_dim_bite_gold_bgr(pb, pg, pr)) ||
                                  is_glare_washed_gold_bgr(pb, pg, pr));
            const bool is_charcoal = !is_splash && !is_warm && !is_gold && is_neutral_charcoal_bgr(pb, pg, pr);

            if (in_mid) {
                ++mid_total_px;
                if (is_splash || is_warm || is_gold) {
                    ++mid_fg_px;
                }
            }
            if (is_charcoal) {
                ++charcoal_px;
            }
            if (is_splash) {
                ++splash_px;
                continue;
            }

            ++unmasked_px;
            if (is_warm) {
                ++warm_hook_px;
                ++patch_hook_unmasked_px;
            }
            if (is_gold) {
                ++gold_px;
            }
            const bool tpl_is_warm = is_dark_hook_core_bgr(tb, tg, tr);
            if (tpl_is_warm) {
                ++tpl_hook_unmasked_px;
                if (is_warm) {
                    ++hook_overlap_px;
                }
            }

            const std::uint64_t p_vals[3] = {
                static_cast<std::uint64_t>(pb),
                static_cast<std::uint64_t>(pg),
                static_cast<std::uint64_t>(pr),
            };
            const std::uint64_t t_vals[3] = {
                static_cast<std::uint64_t>(tb),
                static_cast<std::uint64_t>(tg),
                static_cast<std::uint64_t>(tr),
            };
            for (int c = 0; c < 3; ++c) {
                sum_p[c] += p_vals[c];
                sum_t[c] += t_vals[c];
                sq_p[c] += p_vals[c] * p_vals[c];
                sq_t[c] += t_vals[c] * t_vals[c];
                dot[c] += p_vals[c] * t_vals[c];
            }
        }
    }

    // 1. 至少 58% 图标区域未被白水花淹没，拒绝大面积反光误判。
    if (unmasked_px * 100 < total_px * 58) {
        return false;
    }
    // 2. 严格排斥任务方向信标（中性炭灰圆心）。
    if (charcoal_px * 100 > total_px * 8 || warm_hook_px < charcoal_px * 2 + 4) {
        return false;
    }
    // 3. 暖棕钩核与亮黄包络比例约束（同步排除纯亮沙与暗石块）。
    const double inv_unmasked = 1.0 / static_cast<double>(unmasked_px);
    const double warm_ratio = static_cast<double>(warm_hook_px) * inv_unmasked;
    const double gold_ratio = static_cast<double>(gold_px) * inv_unmasked;
    if (warm_ratio < 0.08 || warm_ratio > 0.58) {
        return false;
    }
    if (gold_ratio < 0.36 || (warm_ratio + gold_ratio) < 0.60) {
        return false;
    }
    // 4. 水滴/气泡中段紧凑包络填充校验（排除细碎条状沙砾反光）。
    if (mid_total_px <= 0 || static_cast<double>(mid_fg_px) / static_cast<double>(mid_total_px) < 0.65) {
        return false;
    }

    // 5. 未遮挡区三通道 CCoeffNormed 轮廓保真度。
    double cov = 0.0;
    double var_p = 0.0;
    double var_t = 0.0;
    for (int c = 0; c < 3; ++c) {
        const double sp = static_cast<double>(sum_p[c]);
        const double st = static_cast<double>(sum_t[c]);
        cov += static_cast<double>(dot[c]) - (sp * st) * inv_unmasked;
        var_p += std::max(0.0, static_cast<double>(sq_p[c]) - (sp * sp) * inv_unmasked);
        var_t += std::max(0.0, static_cast<double>(sq_t[c]) - (st * st) * inv_unmasked);
    }
    if (var_p <= 1e-6 || var_t <= 1e-6) {
        return false;
    }
    const double masked_cc = cov / std::sqrt(var_p * var_t);

    // 6. 存在明显水花遮挡 (>=5%) 时以掩膜相关性恢复鱼钩轮廓；无局部水花时收紧原底分并校验暖棕鱼钩核重叠。
    if (splash_px * 100 >= total_px * 5) {
        const double min_masked_cc = std::max(0.76, thr.cc_threshold - 0.02);
        if (masked_cc < min_masked_cc) {
            return false;
        }
        if (tpl_hook_unmasked_px >= 8 &&
            (hook_overlap_px * 100 < tpl_hook_unmasked_px * 45 ||
             hook_overlap_px * 100 < patch_hook_unmasked_px * 38)) {
            return false;
        }
        out_effective_cc = std::max(raw_cc, masked_cc);
        return true;
    }

    const double min_haze_cc = std::max(0.62, thr.cc_threshold - 0.08);
    const double min_haze_sq = std::max(0.52, thr.sq_threshold - 0.10);
    if (raw_cc < min_haze_cc || raw_sq < min_haze_sq) {
        return false;
    }
    if (tpl_hook_unmasked_px < 8 ||
        hook_overlap_px * 100 < tpl_hook_unmasked_px * 48 ||
        hook_overlap_px * 100 < patch_hook_unmasked_px * 40) {
        return false;
    }
    out_effective_cc = raw_cc;
    return true;
}

} // namespace

bool BiteDetector::set_template(const Image& template_bgr, double ui_scale) {
    if (template_bgr.empty() || template_bgr.channels() < 3) {
        return false;
    }
    base_template_ = to_bgr24(template_bgr.view());
    tpl_scale_ = 1.0;
    rebuild_templates(ui_scale > 0.05 ? ui_scale : 1.0);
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
    rebuild_templates((ui_scale > 0.05 ? ui_scale : 1.0) * tpl_scale_);
    return Result<bool>::success(true);
}

void BiteDetector::ensure_ui_scale(double ui_scale) {
    if (base_template_.empty() || ui_scale <= 0.05) {
        return;
    }
    const double eff_ui = ui_scale * tpl_scale_;
    if (std::abs(eff_ui - built_ui_scale_) > 1e-3) {
        rebuild_templates(eff_ui);
    }
}

void BiteDetector::rebuild_templates(double ui_scale) {
    templates_full_.clear();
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
        templates_full_.push_back({rel_s, std::move(tpl)});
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
    const double strong_cc = std::max(0.88, thr.cc_threshold + 0.08);
    const double strong_sq = std::max(0.82, thr.sq_threshold + 0.08);
    const double near_cc_floor = std::max(0.54, thr.cc_threshold - 0.20);
    const double near_sq_floor = std::max(0.45, thr.sq_threshold - 0.22);
    for (const auto& item : templates_full_) {
        const int tw = item.bgr.width();
        const int th = item.bgr.height();
        if (crop.width() < tw || crop.height() < th) {
            continue;
        }
        const MatchResult cc = match_template_best(crop, item.bgr.view(), MatchMethod::CCoeffNormed);
        if (!cc.valid || cc.score < near_cc_floor) {
            continue;
        }
        const ImageView patch = crop.subview({cc.location.x, cc.location.y, tw, th});
        const double sq = match_patch_score(patch, item.bgr.view(), MatchMethod::OneMinusSqDiffNormed);
        if (sq < near_sq_floor) {
            continue;
        }

        const bool primary_hit = (cc.score >= thr.cc_threshold && sq >= thr.sq_threshold);
        double eff_cc = cc.score;
        bool morph_hit = false;
        if (!primary_hit) {
            morph_hit = verify_hook_morphology_and_glare_cc(
                patch, item.bgr.view(), from_dim, cc.score, sq, thr, eff_cc);
            if (!morph_hit) {
                continue;
            }
        }

        BiteHit candidate;
        candidate.box = {offset_x + cc.location.x, offset_y + cc.location.y, tw, th};
        candidate.cc_score = eff_cc;
        candidate.sq_score = sq;
        candidate.scale = item.scale;
        candidate.from_dim_mode = from_dim;
        candidate.from_pyramid = from_pyramid;
        candidate.from_morph_fallback = morph_hit;

        auto rank = [](const BiteHit& h) {
            return std::make_tuple(!h.from_morph_fallback, h.cc_score, h.sq_score);
        };
        if (!current_best.has_value() || rank(candidate) > rank(*current_best)) {
            current_best = candidate;
        }
        if (primary_hit && candidate.cc_score >= strong_cc && candidate.sq_score >= strong_sq) {
            break;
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
                                            const BiteDetectThresholds* thresholds,
                                            std::optional<Point> bobber_hint) {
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

    // Stage 1：零 resize 跳采样预筛（720p 全区步长 3 -> 373x207 网格，单遍同时分类亮金 / 暗金 / 深棕核）。
    const bool small_roi = (cw <= static_cast<int>(std::lround(300.0 * ui_scale)) &&
                            ch <= static_cast<int>(std::lround(300.0 * ui_scale)));
    const int step = std::max(2, static_cast<int>(std::lround((small_roi ? 2.0 : 3.0) * ui_scale)));
    const int gw = (cw + step - 1) / step;
    const int gh = (ch + step - 1) / step;
    const std::size_t grid_total = static_cast<std::size_t>(gw) * static_cast<std::size_t>(gh);
    if (grid_total == 0) {
        commit_stats();
        return std::nullopt;
    }

    // grid 值语义：0=无，1=暗金，2=亮金；dark_grid 仅用于亮金铺屏时 0.2ms 提取深棕鱼钩孤岛。
    std::vector<std::uint8_t> gold_grid(grid_total, 0);
    std::vector<std::uint8_t> dark_grid(grid_total, 0);
    int bright_cells = 0;
    int dim_cells = 0;
    const int sc = crop.channels();
    for (int gy = 0; gy < gh; ++gy) {
        const int py = std::min(ch - 1, gy * step + step / 2);
        const std::uint8_t* srow = crop.row(py);
        const std::size_t row_off = static_cast<std::size_t>(gy) * static_cast<std::size_t>(gw);
        for (int gx = 0; gx < gw; ++gx) {
            const int px = std::min(cw - 1, gx * step + step / 2);
            const int b = srow[px * sc + 0];
            const int g = srow[px * sc + 1];
            const int r = srow[px * sc + 2];
            const std::size_t idx = row_off + static_cast<std::size_t>(gx);
            if (is_bright_bite_gold_bgr(b, g, r)) {
                gold_grid[idx] = 2;
                ++bright_cells;
            } else if (is_dim_bite_gold_bgr(b, g, r)) {
                gold_grid[idx] = 1;
                ++dim_cells;
            } else if (is_dark_hook_core_bgr(b, g, r)) {
                dark_grid[idx] = 1;
            }
        }
    }

    struct CandBox {
        int x0 = 0;
        int y0 = 0;
        int x1 = 0;
        int y1 = 0;
        double priority = 0.0;
    };

    const int pad = std::max(8, static_cast<int>(std::lround(14.0 * ui_scale)));
    const int min_w_px = std::max(8, static_cast<int>(std::lround(10.0 * ui_scale)));
    const int min_h_px = std::max(8, static_cast<int>(std::lround(12.0 * ui_scale)));
    const int max_w_px = std::max(60, static_cast<int>(std::lround(155.0 * ui_scale)));
    const int max_h_px = std::max(60, static_cast<int>(std::lround(165.0 * ui_scale)));

    auto score_priority = [&](int cx_crop, int cy_crop, int bw, int bh) -> double {
        double p = 0.0;
        if (bobber_hint.has_value()) {
            const double hx = static_cast<double>(bobber_hint->x - search_roi.x);
            const double hy = static_cast<double>(bobber_hint->y - search_roi.y) - 32.0 * ui_scale;
            const double dist = std::hypot(static_cast<double>(cx_crop) - hx, static_cast<double>(cy_crop) - hy) /
                                ui_scale;
            p -= dist * 0.5;
        }
        // 偏好接近真实黄钩气泡/模板尺度 (24..85px@720p) 的紧凑目标。
        const double ideal = 48.0 * ui_scale;
        p -= (std::abs(static_cast<double>(bw) - ideal) + std::abs(static_cast<double>(bh) - ideal)) * 0.15;
        return p;
    };

    auto merge_and_sort = [](std::vector<CandBox>& boxes) {
        if (boxes.size() > 1) {
            std::sort(boxes.begin(), boxes.end(), [](const CandBox& a, const CandBox& b) {
                return std::tie(a.x0, a.y0, a.x1, a.y1) < std::tie(b.x0, b.y0, b.x1, b.y1);
            });
            std::vector<CandBox> merged;
            merged.reserve(boxes.size());
            for (const CandBox& bx : boxes) {
                bool placed = false;
                for (CandBox& mb : merged) {
                    if (bx.x0 <= mb.x1 && bx.x1 >= mb.x0 && bx.y0 <= mb.y1 && bx.y1 >= mb.y0) {
                        mb.x0 = std::min(mb.x0, bx.x0);
                        mb.y0 = std::min(mb.y0, bx.y0);
                        mb.x1 = std::max(mb.x1, bx.x1);
                        mb.y1 = std::max(mb.y1, bx.y1);
                        mb.priority = std::max(mb.priority, bx.priority);
                        placed = true;
                        break;
                    }
                }
                if (!placed) merged.push_back(bx);
            }
            boxes = std::move(merged);
        }
        std::sort(boxes.begin(), boxes.end(), [](const CandBox& a, const CandBox& b) {
            return a.priority > b.priority;
        });
    };

    // Stage 2B：亮金大面积铺屏（日落/金色沙滩，亮金占比 > 18%）：
    // 严禁全图全分辨率或慢速 8 尺度半图模板扫屏，直接提取“被亮金包围的紧凑深棕鱼钩孤岛”精搜，耗时 < 0.5ms。
    const double bright_ratio = static_cast<double>(bright_cells) / static_cast<double>(grid_total);
    if (bright_ratio > 0.18) {
        stats.used_pyramid_fallback = true;
        stats.used_full_frame_full_res = false;
        const auto dark_blobs = extract_grid_blobs(dark_grid, gw, gh, /*min_val=*/1, /*min_cells=*/2);
        std::vector<CandBox> cands;
        const int ring_r = std::max(2, static_cast<int>(std::lround(12.0 * ui_scale / static_cast<double>(step))));
        for (const GridBlob& b : dark_blobs) {
            const int bw = (b.gx1 - b.gx0 + 1) * step;
            const int bh = (b.gy1 - b.gy0 + 1) * step;
            if (bw < min_w_px / 2 || bh < min_h_px / 2 || bw > max_w_px || bh > max_h_px) {
                continue;
            }
            // 校验深棕孤岛四周是否被亮金像素环绕（排除普通暗石/暗礁）。
            const int cgx = (b.gx0 + b.gx1) / 2;
            const int cgy = (b.gy0 + b.gy1) / 2;
            int gold_sides = 0;
            const int dirs[4][2] = {{ring_r, 0}, {-ring_r, 0}, {0, ring_r}, {0, -ring_r}};
            for (const auto& d : dirs) {
                const int nx = std::clamp(cgx + d[0], 0, gw - 1);
                const int ny = std::clamp(cgy + d[1], 0, gh - 1);
                if (gold_grid[static_cast<std::size_t>(ny) * static_cast<std::size_t>(gw) +
                              static_cast<std::size_t>(nx)] >= 2) {
                    ++gold_sides;
                }
            }
            if (gold_sides < 3) continue;

            const int rx0 = b.gx0 * step;
            const int ry0 = b.gy0 * step;
            const int rx1 = std::min(cw, (b.gx1 + 1) * step);
            const int ry1 = std::min(ch, (b.gy1 + 1) * step);
            if (override_search_roi == nullptr &&
                is_in_hud_corner_exclusion(search_roi.x + (rx0 + rx1) / 2, search_roi.y + (ry0 + ry1) / 2, mapper)) {
                continue;
            }
            const int sx0 = std::max(0, rx0 - pad);
            const int sy0 = std::max(0, ry0 - pad);
            const int sx1 = std::min(cw, rx1 + pad);
            const int sy1 = std::min(ch, ry1 + pad);
            cands.push_back({sx0, sy0, sx1, sy1, score_priority((rx0 + rx1) / 2, (ry0 + ry1) / 2, bw, bh)});
        }
        merge_and_sort(cands);
        if (cands.size() > 4) cands.resize(4);
        stats.coarse_peaks = static_cast<int>(cands.size());
        stats.candidate_boxes = static_cast<int>(cands.size());
        std::optional<BiteHit> best;
        for (const CandBox& cb : cands) {
            const Rect sub{cb.x0, cb.y0, cb.x1 - cb.x0, cb.y1 - cb.y0};
            stats.searched_area_px += sub.area();
            best = match_in_crop(crop.subview(sub), search_roi.x + cb.x0, search_roi.y + cb.y0,
                                 std::move(best), /*from_dim=*/false, /*from_pyramid=*/true, thr);
            if (best.has_value() && !best->from_morph_fallback &&
                best->cc_score >= std::max(0.88, thr.cc_threshold + 0.08)) {
                break;
            }
        }
        stats.used_morph_fallback = best.has_value() && best->from_morph_fallback;
        commit_stats();
        return best;
    }

    // Stage 2A：常规场景（先亮金、无候选再退暗夜低亮暖金），结合三层结构 5x5 快筛剔除纯色干扰。
    const int min_bright_cells = std::max(3, static_cast<int>(std::lround(4.0 * ui_scale * ui_scale)));
    const int min_dim_cells = std::max(2, static_cast<int>(std::lround(2.5 * ui_scale * ui_scale)));
    bool dim_only_mode = false;
    std::uint8_t min_grid_val = 2;
    int min_blob_cells = min_bright_cells;

    if (bright_cells < min_bright_cells) {
        const int total_warm = bright_cells + dim_cells;
        const double warm_ratio = static_cast<double>(total_warm) / static_cast<double>(grid_total);
        if (total_warm < min_dim_cells || warm_ratio > 0.06) {
            commit_stats();
            return std::nullopt;
        }
        dim_only_mode = true;
        stats.used_dim_mode = true;
        min_grid_val = 1;
        min_blob_cells = min_dim_cells;
    }

    const auto blobs = extract_grid_blobs(gold_grid, gw, gh, min_grid_val, min_blob_cells);
    std::vector<CandBox> cands;
    cands.reserve(blobs.size());
    for (const GridBlob& b : blobs) {
        const int rx0 = b.gx0 * step;
        const int ry0 = b.gy0 * step;
        const int rx1 = std::min(cw, (b.gx1 + 1) * step);
        const int ry1 = std::min(ch, (b.gy1 + 1) * step);
        const int bw = rx1 - rx0;
        const int bh = ry1 - ry0;
        if (bw < min_w_px || bh < min_h_px || bw > max_w_px || bh > max_h_px) {
            continue;
        }
        const double aspect = static_cast<double>(bw) / std::max(1.0, static_cast<double>(bh));
        if (aspect < 0.38 || aspect > 2.05) {
            continue;
        }
        if (override_search_roi == nullptr &&
            is_in_hud_corner_exclusion(search_roi.x + (rx0 + rx1) / 2, search_roi.y + (ry0 + ry1) / 2, mapper)) {
            continue;
        }
        if (!has_dark_hook_interior_structure(crop, rx0, ry0, rx1, ry1)) {
            continue;
        }
        const int sx0 = std::max(0, rx0 - pad);
        const int sy0 = std::max(0, ry0 - pad);
        const int sx1 = std::min(cw, rx1 + pad);
        const int sy1 = std::min(ch, ry1 + pad);
        cands.push_back({sx0, sy0, sx1, sy1, score_priority((rx0 + rx1) / 2, (ry0 + ry1) / 2, bw, bh)});
    }

    merge_and_sort(cands);
    const std::size_t max_cands = dim_only_mode ? 4u : 6u;
    if (cands.size() > max_cands) {
        cands.resize(max_cands);
    }
    stats.candidate_boxes = static_cast<int>(cands.size());

    // Stage 3：紧凑候选框 5 尺度模板精验，强命中立即早退。
    std::optional<BiteHit> best;
    for (const CandBox& cb : cands) {
        const Rect sub{cb.x0, cb.y0, cb.x1 - cb.x0, cb.y1 - cb.y0};
        stats.searched_area_px += sub.area();
        best = match_in_crop(crop.subview(sub), search_roi.x + cb.x0, search_roi.y + cb.y0,
                             std::move(best), dim_only_mode, /*from_pyramid=*/false, thr);
        if (best.has_value() && !best->from_morph_fallback &&
            best->cc_score >= std::max(0.88, thr.cc_threshold + 0.08)) {
            break;
        }
    }

    stats.used_morph_fallback = best.has_value() && best->from_morph_fallback;
    commit_stats();
    return best;
}

} // namespace petit
