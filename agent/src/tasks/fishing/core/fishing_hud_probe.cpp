#include "petit/tasks.hpp"
#include "../../task_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <vector>

#include "petit/png_loader.hpp"

namespace petit {

Result<bool> TemplateHudProbe::load_from_resolver(const ResourceResolver& resolver) {
    const auto path = resolver.resolve_image("fishing/rod_action_icon.png");
    if (!path.has_value()) return Result<bool>::success(false);
    auto img = load_png_file(*path);
    if (!img.ok()) return Result<bool>::failure("加载 rod_action_icon.png 失败: " + img.error);
    set_rod_action_template(img.value);
    rod_tpl_scale_ = resolver.resolve_image_scale_factor("fishing/rod_action_icon.png");
    return Result<bool>::success(true);
}

void TemplateHudProbe::set_rod_action_template(const Image& img) {
    rod_gray_ = to_gray8(img.view());
    rod_tpl_scale_ = 1.0;
}

double TemplateHudProbe::rod_match_score(const ImageView& frame, const CoordMapper& mapper) const {
    if (rod_gray_.empty() || frame.empty()) return 0.0;
    const Rect roi = mapper.roi("rod_action").clamped(frame.width(), frame.height());
    if (roi.empty()) return 0.0;
    const double s = std::max(0.25, mapper.scale() * rod_tpl_scale_);
    const int base_tw = std::max(6, static_cast<int>(std::lround(rod_gray_.width() * s)));
    const int base_th = std::max(6, static_cast<int>(std::lround(rod_gray_.height() * s)));
    const Image tpl = (base_tw == rod_gray_.width() && base_th == rod_gray_.height())
                          ? rod_gray_
                          : resize(rod_gray_.view(), base_tw, base_th,
                                   s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
    const Image crop = to_gray8(frame.subview(roi));
    if (crop.width() < tpl.width() || crop.height() < tpl.height()) return 0.0;

    // 过场纯白/纯黑或极低对比度渐变块绝不视为钓竿 HUD 图标。
    double sum = 0.0;
    double sq = 0.0;
    const int n_px = crop.width() * crop.height();
    for (int y = 0; y < crop.height(); ++y) {
        const std::uint8_t* row = crop.row(y);
        for (int x = 0; x < crop.width(); ++x) {
            const double v = static_cast<double>(row[x]);
            sum += v;
            sq += v * v;
        }
    }
    const double mean = sum / static_cast<double>(std::max(1, n_px));
    const double var = std::max(0.0, sq / static_cast<double>(std::max(1, n_px)) - mean * mean);
    if (var < 144.0) { // std < 12.0
        return 0.0;
    }

    // r112: 720p+ 下 rod_action ROI (114x112) 与 64x64 模板先在 0.5x 降采样做粗匹配（~8ms），
    // 落入边界带 [0.48, 0.66) 时回退全分辨率精校；紧致 ROI 未命中时扩大 ROI（±32px）+ 宽尺度兜底适配异形屏/安全区偏移。
    static constexpr double kMults[6] = {1.15, 1.22, 1.08, 0.90, 0.82, 1.30};
    auto match_crop_fast = [&](const Image& c) -> double {
        if (c.width() >= 80 && c.height() >= 80 && tpl.width() >= 36 && tpl.height() >= 36) {
            const Image crop_h = resize(c.view(), c.width() / 2, c.height() / 2, InterpMode::Area);
            auto match_half = [&](double mult) -> double {
                const double eff = s * mult * 0.5;
                const int tw = std::max(6, static_cast<int>(std::lround(rod_gray_.width() * eff)));
                const int th = std::max(6, static_cast<int>(std::lround(rod_gray_.height() * eff)));
                if (crop_h.width() < tw || crop_h.height() < th) return 0.0;
                const Image ft = resize(rod_gray_.view(), tw, th, InterpMode::Area);
                const MatchResult mr = match_template_best(crop_h.view(), ft.view(), MatchMethod::CCoeffNormed);
                return mr.valid ? std::max(0.0, mr.score) : 0.0;
            };
            double best_h = match_half(1.0);
            double best_mult = 1.0;
            if (best_h >= kRodCcThreshold + 0.04) {
                return best_h;
            }
            for (double mult : kMults) {
                const double sc = match_half(mult);
                if (sc > best_h) {
                    best_h = sc;
                    best_mult = mult;
                }
                if (best_h >= kRodCcThreshold + 0.04) {
                    return best_h;
                }
            }
            if (best_h < kRodCcThreshold - 0.14) {
                return best_h;
            }
            const double eff = s * best_mult;
            const int tw = std::max(6, static_cast<int>(std::lround(rod_gray_.width() * eff)));
            const int th = std::max(6, static_cast<int>(std::lround(rod_gray_.height() * eff)));
            if (c.width() >= tw && c.height() >= th) {
                const Image ft = resize(rod_gray_.view(), tw, th, eff < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
                const MatchResult mr = match_template_best(c.view(), ft.view(), MatchMethod::CCoeffNormed);
                if (mr.valid) {
                    return std::max(0.0, mr.score);
                }
            }
            return best_h;
        }
        const MatchResult res = match_template_best(c.view(), tpl.view(), MatchMethod::CCoeffNormed);
        double best = res.valid ? std::max(0.0, res.score) : 0.0;
        if (best >= kRodCcThreshold) {
            return best;
        }
        for (double mult : kMults) {
            const double eff = s * mult;
            const int tw = std::max(6, static_cast<int>(std::lround(rod_gray_.width() * eff)));
            const int th = std::max(6, static_cast<int>(std::lround(rod_gray_.height() * eff)));
            if (c.width() < tw || c.height() < th) continue;
            const Image ft = resize(rod_gray_.view(), tw, th, eff < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
            const MatchResult mr = match_template_best(c.view(), ft.view(), MatchMethod::CCoeffNormed);
            if (mr.valid && mr.score > best) {
                best = mr.score;
                if (best >= kRodCcThreshold) {
                    return best;
                }
            }
        }
        return best;
    };

    double best = match_crop_fast(crop);
    if (best >= kRodCcThreshold) {
        return best;
    }
    const int pad = std::max(12, static_cast<int>(std::lround(32.0 * mapper.scale())));
    const Rect wide_roi = Rect{roi.x - pad, roi.y - pad, roi.w + 2 * pad, roi.h + 2 * pad}
                              .clamped(frame.width(), frame.height());
    if (wide_roi.w > roi.w || wide_roi.h > roi.h) {
        const Image wide_crop = to_gray8(frame.subview(wide_roi));
        if (wide_crop.width() >= tpl.width() && wide_crop.height() >= tpl.height()) {
            best = std::max(best, match_crop_fast(wide_crop));
        }
    }
    return best;
}

namespace {

int hud_luma_at(const ImageView& frame, int x, int y) {
    const int cx = std::clamp(x, 0, frame.width() - 1);
    const int cy = std::clamp(y, 0, frame.height() - 1);
    const auto* p = frame.ptr(cx, cy);
    return (p[0] * 114 + p[1] * 587 + p[2] * 299) / 1000;
}

int hud_sat_at(const ImageView& frame, int x, int y) {
    const int cx = std::clamp(x, 0, frame.width() - 1);
    const int cy = std::clamp(y, 0, frame.height() - 1);
    const auto* p = frame.ptr(cx, cy);
    return std::max({p[0], p[1], p[2]}) - std::min({p[0], p[1], p[2]});
}

// 校验右侧 tool_wheel 是否呈现空闲态实心米白圆钮（内亮低饱和、外圈明显更暗），抛竿/收线/弹窗/白屏下均不成立。
bool has_tool_wheel_cream_badge(const ImageView& frame, const CoordMapper& mapper) {
    const double scale = mapper.scale();
    const Point base = mapper.point("tool_wheel");
    const double r_in = 18.0 * scale;
    const double r_out = 54.0 * scale;
    constexpr int kRays = 16;
    const int dy_step = static_cast<int>(std::lround(16.0 * scale));
    for (int dy : {0, dy_step, -dy_step}) {
        const Point wheel{base.x, base.y + dy};
        if (wheel.x < static_cast<int>(r_out) || wheel.x >= frame.width() - static_cast<int>(r_out) ||
            wheel.y < static_cast<int>(r_out) || wheel.y >= frame.height() - static_cast<int>(r_out)) {
            continue;
        }
        std::array<int, kRays> win_vals{};
        std::array<int, kRays> wout_vals{};
        std::array<int, kRays> wsat_vals{};
        for (int i = 0; i < kRays; ++i) {
            const double ang = 2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(kRays);
            const double cx = std::cos(ang);
            const double cy = std::sin(ang);
            const int ix = wheel.x + static_cast<int>(std::lround(cx * r_in));
            const int iy = wheel.y + static_cast<int>(std::lround(cy * r_in));
            const int ox = wheel.x + static_cast<int>(std::lround(cx * r_out));
            const int oy = wheel.y + static_cast<int>(std::lround(cy * r_out));
            win_vals[static_cast<std::size_t>(i)] = hud_luma_at(frame, ix, iy);
            wsat_vals[static_cast<std::size_t>(i)] = hud_sat_at(frame, ix, iy);
            wout_vals[static_cast<std::size_t>(i)] = hud_luma_at(frame, ox, oy);
        }
        std::ranges::sort(win_vals);
        std::ranges::sort(wout_vals);
        std::ranges::sort(wsat_vals);
        const int win_med = win_vals[kRays / 2];
        const int wout_med = wout_vals[kRays / 2];
        const int wsat_med = wsat_vals[kRays / 2];
        if (win_med >= 175 && win_med >= wout_med + 25 && wsat_med <= 55) {
            // 防止庭院米白波点地砖误判为空闲态 tool_wheel 圆钮：
            // 真实 tool_wheel 内部必有深色工具图标笔画（r<=18 内至少 10% 像素比底色暗 >=40 且 luma<=175），
            // 且外缘米白圆环（r=30）亮度 >= 190；波点地砖内部平滑无图标（dark_frac≈0）。
            const double r_rim = 30.0 * scale;
            std::array<int, kRays> rim_vals{};
            for (int i = 0; i < kRays; ++i) {
                const double ang = 2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(kRays);
                const int rx = wheel.x + static_cast<int>(std::lround(std::cos(ang) * r_rim));
                const int ry = wheel.y + static_cast<int>(std::lround(std::sin(ang) * r_rim));
                rim_vals[static_cast<std::size_t>(i)] = hud_luma_at(frame, rx, ry);
            }
            std::ranges::sort(rim_vals);
            if (rim_vals[kRays / 2] < 190) {
                continue;
            }
            const int core_rad = std::max(6, static_cast<int>(std::lround(18.0 * scale)));
            const int core_step = std::max(1, static_cast<int>(std::lround(2.0 * scale)));
            int core_total = 0;
            int core_dark = 0;
            for (int py = -core_rad; py <= core_rad; py += core_step) {
                for (int px = -core_rad; px <= core_rad; px += core_step) {
                    if (px * px + py * py > core_rad * core_rad) continue;
                    const int lv = hud_luma_at(frame, wheel.x + px, wheel.y + py);
                    ++core_total;
                    if (lv <= win_med - 40 && lv <= 175) {
                        ++core_dark;
                    }
                }
            }
            if (core_total > 0 && core_dark * 10 >= core_total) {
                return true;
            }
        }
    }
    return false;
}

// 移动端抛竿主按钮（cast_button）几何兜底：识别「斜向 / 分节弯竿 + 顶部宽幅细鱼线 + 右下角空缺」轮廓，
// 免疫钓竿皮肤/配色差异、暗绿水面/树荫背景及轻微偏移，同时严格排斥斧头（\ 方向+2连通域）与空手/弹窗。
bool has_mobile_rod_cast_glyph(const ImageView& frame, const CoordMapper& mapper) {
    const double scale = mapper.scale();
    const Point center = mapper.point("cast_button");
    const int radius = std::max(24, static_cast<int>(std::lround(58.0 * scale)));
    const Rect roi = Rect{center.x - radius, center.y - radius, 2 * radius + 1, 2 * radius + 1}
                         .clamped(frame.width(), frame.height());
    if (roi.w < 32 || roi.h < 32) return false;

    constexpr int n = 64;
    const Image small = resize(frame.subview(roi), n, n, InterpMode::Area);
    if (small.empty()) return false;

    std::array<int, n * n> lumas{};
    Image mask(n, n, PixelFormat::Gray8);
    for (int y = 0; y < n; ++y) {
        for (int x = 0; x < n; ++x) {
            const auto* p = small.ptr(x, y);
            const int luma = (p[0] * 114 + p[1] * 587 + p[2] * 299) / 1000;
            lumas[static_cast<std::size_t>(y * n + x)] = luma;
            if (y >= 2 && y < n - 2 && x >= 2 && x < n - 2) {
                const int peak = std::max({p[0], p[1], p[2]});
                const int low = std::min({p[0], p[1], p[2]});
                if (low >= 155 && peak - low <= 55) {
                    mask.row(y)[x] = 255;
                }
            }
        }
    }
    std::nth_element(lumas.begin(), lumas.begin() + lumas.size() / 2, lumas.end());
    if (lumas[lumas.size() / 2] > 165) {
        return false;
    }

    Image fmask(n, n, PixelFormat::Gray8);
    int comp_count = 0;
    int total = 0;
    int bx0 = n, by0 = n, bx1 = 0, by1 = 0;
    for (int y = 2; y < n - 2; ++y) {
        for (int x = 2; x < n - 2; ++x) {
            if (!mask.row(y)[x]) continue;
            std::vector<Point> seen = {{x, y}};
            mask.row(y)[x] = 0;
            for (std::size_t i = 0; i < seen.size(); ++i) {
                const Point q = seen[i];
                for (Point d : std::array{Point{0, -1}, Point{0, 1}, Point{-1, 0}, Point{1, 0}}) {
                    const Point p{q.x + d.x, q.y + d.y};
                    if (!mask.row(p.y)[p.x]) continue;
                    mask.row(p.y)[p.x] = 0;
                    seen.push_back(p);
                }
            }
            if (seen.size() < 4) continue;
            ++comp_count;
            total += static_cast<int>(seen.size());
            for (Point p : seen) {
                fmask.row(p.y)[p.x] = 1;
                bx0 = std::min(bx0, p.x);
                by0 = std::min(by0, p.y);
                bx1 = std::max(bx1, p.x + 1);
                by1 = std::max(by1, p.y + 1);
            }
        }
    }
    if (comp_count < 3 || total < 100 || total > 680) return false;

    const int bw = bx1 - bx0;
    const int bh = by1 - by0;
    if (bw < 22 || bh < 22 || bw > 58 || bh > 58) return false;
    const double aspect = static_cast<double>(bw) / static_cast<double>(bh);
    const double fill = static_cast<double>(total) / static_cast<double>(bw * bh);
    if (aspect < 0.65 || aspect > 1.45 || fill < 0.07 || fill > 0.30) return false;

    const int my = by0 + bh / 2;
    const int mx = bx0 + bw / 2;
    const int top_end = by0 + std::max(1, static_cast<int>(std::lround(bh * 0.42)));
    int q_tl = 0, q_tr = 0, q_bl = 0, q_br = 0;
    int top_cnt = 0, top_min_x = n, top_max_x = -1;
    double sx = 0.0, sy = 0.0;
    for (int y = by0; y < by1; ++y) {
        const auto* row = fmask.row(y);
        for (int x = bx0; x < bx1; ++x) {
            if (!row[x]) continue;
            sx += static_cast<double>(x - bx0);
            sy += static_cast<double>(y - by0);
            if (y < my) {
                if (x < mx) ++q_tl;
                else ++q_tr;
            } else {
                if (x < mx) ++q_bl;
                else ++q_br;
            }
            if (y < top_end) {
                ++top_cnt;
                top_min_x = std::min(top_min_x, x);
                top_max_x = std::max(top_max_x, x);
            }
        }
    }
    if (q_tl < total * 0.08 || q_tr < total * 0.10 || q_bl < total * 0.25 || q_br > total * 0.12) {
        return false;
    }
    if (top_cnt == 0 || top_max_x < top_min_x) return false;
    const double top_span = static_cast<double>(top_max_x - top_min_x + 1) / static_cast<double>(bw);
    const double top_fill = static_cast<double>(top_cnt) / static_cast<double>(std::max(1, (top_end - by0) * bw));
    if (top_span < 0.70 || top_fill > 0.32) return false;

    const double mean_x = sx / static_cast<double>(total);
    const double mean_y = sy / static_cast<double>(total);
    double vx = 0.0, vy = 0.0, cov = 0.0;
    for (int y = by0; y < by1; ++y) {
        const auto* row = fmask.row(y);
        for (int x = bx0; x < bx1; ++x) {
            if (!row[x]) continue;
            const double dx = static_cast<double>(x - bx0) - mean_x;
            const double dy = static_cast<double>(y - by0) - mean_y;
            vx += dx * dx;
            vy += dy * dy;
            cov += dx * dy;
        }
    }
    const double denom = std::sqrt(vx * vy);
    if (denom <= 1e-6) return false;
    const double corr = cov / denom;
    return corr <= -0.20;
}

bool has_mobile_rod_hud_fallback(const ImageView& frame, const CoordMapper& mapper) {
    if (frame.empty() || (frame.channels() != 3 && frame.channels() != 4) ||
        frame.width() < 320 || frame.height() < 240) {
        return false;
    }
    return has_tool_wheel_cream_badge(frame, mapper) && has_mobile_rod_cast_glyph(frame, mapper);
}

bool is_hud_corner_bag_warm_bgr(int b, int g, int r) noexcept {
    return r > 165 && g > 115 && b < 120;
}

bool is_hud_corner_phone_warm_bgr(int b, int g, int r) noexcept {
    return r > 175 && g > 145 && b < 155;
}

double hud_corner_pixel_ratio(const ImageView& frame_bgr,
                              const Rect& roi,
                              bool (*pred)(int, int, int)) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return 0.0;
    const Rect r = roi.clamped(frame_bgr.width(), frame_bgr.height());
    if (r.empty()) return 0.0;
    const int ch = frame_bgr.channels();
    int hits = 0;
    int total = 0;
    for (int y = r.y; y < r.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = r.x; x < r.right(); ++x) {
            const std::uint8_t* px = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            if (pred(px[0], px[1], px[2])) ++hits;
            ++total;
        }
    }
    return (total > 0) ? (static_cast<double>(hits) / static_cast<double>(total)) : 0.0;
}

// 主世界顶角双图标（左上手机 + 右上背包）视觉判据：用于解耦 is_idle_hud 与 is_rod_equipped，
// 使主世界 HUD 可见但未装备钓竿（或钓竿被半透明遮罩遮挡）时 is_idle_hud && !is_rod_equipped 可为真。
bool has_main_world_corner_hud_visual(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const Rect phone_roi = detail::map_720(mapper, 42.0, 18.0, 44.0, 58.0);
    const Rect bag_roi = detail::map_720(mapper, 1186.0, 22.0, 60.0, 54.0);
    const double phone_warm = hud_corner_pixel_ratio(frame_bgr, phone_roi, &is_hud_corner_phone_warm_bgr);
    const double bag_warm = hud_corner_pixel_ratio(frame_bgr, bag_roi, &is_hud_corner_bag_warm_bgr);
    return phone_warm >= 0.07 && bag_warm >= 0.16;
}

} // namespace

bool TemplateHudProbe::is_idle_hud(const ImageView& frame, const CoordMapper& mapper) {
    if (!rod_gray_.empty() && rod_match_score(frame, mapper) >= kRodCcThreshold) {
        return true;
    }
    if (has_mobile_rod_hud_fallback(frame, mapper)) {
        return true;
    }
    // 钓鱼抛竿入水/等咬/咬钩期间左上手机与右上背包仍常驻显示，唯有右侧工具轮圆钮会隐藏；
    // 必须同时确认工具轮圆钮可见，避免钓鱼态被误判为空闲 HUD 锁死浮漂确认与安全收竿。
    return has_main_world_corner_hud_visual(frame, mapper) &&
           has_tool_wheel_cream_badge(frame, mapper);
}

bool TemplateHudProbe::is_rod_equipped(const ImageView& frame, const CoordMapper& mapper) {
    if (rod_gray_.empty()) {
        return true;
    }
    return rod_match_score(frame, mapper) >= kRodCcThreshold ||
           has_mobile_rod_hud_fallback(frame, mapper);
}

} // namespace petit
